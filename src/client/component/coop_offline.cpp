#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "game/game.hpp"

#include "command.hpp"
#include "console.hpp"
#include "game/dvars.hpp"
#include "scheduler.hpp"
#include "gsc/script_extension.hpp"

#include <deque>

#include <utils/hook.hpp>
#include <utils/string.hpp>

// coop_offline: Stufe 8 fuer den Koop-Fork (h2-mod-koop)
// 8:   Welt-Sync. Die UDP-Verbindung der Lobby bleibt nach dem Start offen (coop_state 7).
//      Neue GSC-Funktionen fuer mods/survival/scripts/coop.gsc:
//        coopmode()            0 = kein Koop, 1 = Host, 2 = Client
//        coopconnected()       1, wenn der Partner in den letzten 5 s etwas geschickt hat
//        coopsend(text)        schnell, ohne Bestaetigung (Positionen, 20x pro Sekunde)
//        coopsendreliable(text) mit Bestaetigung + Wiederholung (Kills, Treffer, Wellen)
//        coopreceive()         naechste Nachricht vom Partner oder ""
//        coopname()            Name des Partners
//      Der Host bleibt Chef der Welt: nur er spawnt Gegner, der Client zeigt sie an.
// 6.1: Text-Dvars ueber Dvar_SetCommand setzen (Dvar_SetString braucht 3 Werte)
// 6.2: Dvars erst im ersten Frame registrieren (Absturz direkt beim Spielstart)
//
// Stufe 1-5: Demonware-Pruefungen, Lobby-Sitzung und Menue 12 ueberbrueckt (siehe unten).
//
// Stufe 6 (nach Test: Beitritt wird nicht angezeigt, Status springt auf 0/2,
// Disconnect-Sound):
//   Die eingebaute Koop-Lobby der Engine kann in MW2CR keinen zweiten Spieler aufnehmen:
//   0x140632770  Live_GetXuid      -> "xor eax, eax; ret", jeder Spieler hat XUID 0
//   0x1406AF340  coopConnect (Host) -> Client-XUID == Host-XUID -> "coopReject COOP_WRONGSTATE"
//   0x1405CDBC0  Mitgliederzahl     -> prueft nur Platz 0 (Lobby fuer 1 Spieler kompiliert)
//   0x1405CDFB0 / 0x1405CE3C0       -> Schleifen ueber genau 1 Platz; Platz 1 laege bei
//                                      Sitzung+0x98 mitten in anderen Daten
//   Darum nutzt die Koop-Lobby jetzt eine eigene, kleine UDP-Verbindung (Port 28970)
//   statt startPrivateListen. Sie kuemmert sich um Beitritt, Spielerliste (Name, Level,
//   Bereit), Map- und Wellen-Abgleich, Verbindungsueberwachung und den gemeinsamen Start.
//
// Befehle:  coop_host | coop_join <ip[:port]> | coop_leave | coop_start | coop_status
// Dvars, die die Lobby (coop_lobby.lua) liest:
//   coop_state  0 aus, 1 Host wartet, 2 Host + Partner, 3 verbinde, 4 verbunden, 5 Fehler, 6 Start
//   coop_message, coop_local_ip, coop_bound_port, coop_partner_name, coop_partner_level,
//   coop_partner_ready, coop_partner_mapok, coop_lobby_map, coop_lobby_wave, coop_start_map
// Dvars, die die Lobby schreibt:
//   coop_my_name, coop_my_level, coop_my_ready, coop_my_mapok, coop_lobby_map/-wave (nur Host)
//
// ---- Stufe 1-5 (unveraendert) ----
//   0x140705CD0 Live_IsOnlineBlocked / 0x140632B00 Live_IsWaitingForOnlineServices -> 0
//   0x1405CE80D Lobby-Sitzung ohne Demonware, 0x1403DA80F kein COOP_HOSTTIMEOUT
//   0x1405F4863 / 0x1405F4889 Menue 12 -> LUI-Seite coop_lobby statt altem menudef

namespace coop_offline
{
	namespace
	{
		constexpr auto live_is_online_blocked = 0x140705CD0;
		constexpr auto live_is_waiting_for_online_services = 0x140632B00;
		constexpr auto lobby_session_dw_query = 0x1405CE80D;
		constexpr auto lobby_host_timeout_check = 0x1403DA80F;
		constexpr auto menu12_open_coop_lobby = 0x1405F4863;
		constexpr auto menu12_open_error_popmenu = 0x1405F4889;

		void open_old_menu_stub(void* /*ui_context*/, const char* name)
		{
			if (name && name == "coop_lobby"s)
			{
				game::LUI_OpenMenu(0, "coop_lobby", 0, 0, 0);
				return;
			}

			console::info("[coop] Altes Menue '%s' uebersprungen\n", name ? name : "?");
		}

		void patch_return_zero(const size_t address)
		{
			const std::uint8_t code[] = {0x31, 0xC0, 0xC3}; // xor eax, eax ; ret
			utils::hook::copy(address, code, sizeof(code));
		}

		// ------------------------------------------------------------------
		// Eigene Koop-Lobby ueber UDP
		// ------------------------------------------------------------------

		using steady = std::chrono::steady_clock;

		constexpr auto protocol_tag = "H2COOP1";
		constexpr auto default_port = 28970;
		constexpr auto port_tries = 5;
		constexpr auto partner_timeout = std::chrono::seconds(8);
		constexpr auto connect_timeout = std::chrono::seconds(10);
		constexpr auto start_timeout = std::chrono::seconds(4);
		constexpr auto state_interval = std::chrono::milliseconds(500);
		constexpr auto hello_interval = std::chrono::milliseconds(1000);
		constexpr auto start_interval = std::chrono::milliseconds(250);

		enum lobby_state
		{
			state_idle = 0,
			state_host_waiting = 1,
			state_host_full = 2,
			state_connecting = 3,
			state_connected = 4,
			state_failed = 5,
			state_starting = 6,
			state_ingame = 7,
		};

		struct
		{
			game::dvar_t* state;
			game::dvar_t* message;
			game::dvar_t* port;
			game::dvar_t* bound_port;
			game::dvar_t* local_ip;
			game::dvar_t* partner_name;
			game::dvar_t* partner_level;
			game::dvar_t* partner_ready;
			game::dvar_t* partner_mapok;
			game::dvar_t* lobby_map;
			game::dvar_t* lobby_wave;
			game::dvar_t* start_map;
			game::dvar_t* my_name;
			game::dvar_t* my_level;
			game::dvar_t* my_ready;
			game::dvar_t* my_mapok;
			game::dvar_t* last_ip;
			game::dvar_t* ingame;
		} dv{};

		// ---------- Ingame-Kanal (Stufe 8) ----------
		constexpr auto ingame_ping_interval = std::chrono::milliseconds(1000);
		constexpr auto ingame_alive_window = std::chrono::seconds(5);
		constexpr auto reliable_resend = std::chrono::milliseconds(200);
		constexpr auto reliable_give_up = std::chrono::seconds(60);
		constexpr size_t max_inbox = 1024;
		constexpr size_t max_payload = 1200;

		struct reliable_msg
		{
			std::uint32_t id;
			std::string text;
			steady::time_point first_sent;
			steady::time_point last_sent;
		};

		std::mutex net_mutex;
		std::deque<std::string> inbox;
		std::vector<reliable_msg> outbox;
		std::uint32_t next_reliable_id = 1;
		std::deque<std::uint32_t> seen_reliable; // gegen doppelte Zustellung
		steady::time_point last_ping{};
		int ingame_mode = 0; // 1 Host, 2 Client

		SOCKET sock = INVALID_SOCKET;
		lobby_state state = state_idle;
		bool is_host = false;

		sockaddr_in partner{};
		bool has_partner = false;

		steady::time_point last_recv{};
		steady::time_point last_state_sent{};
		steady::time_point last_hello{};
		steady::time_point last_start_sent{};
		steady::time_point phase_started{};

		bool wsa_ready = false;

		// ---------- Dvar-Helfer ----------

		void set_string(game::dvar_t* dvar, const std::string& value)
		{
			if (!dvar)
			{
				return;
			}

			const auto* current = dvar->current.string;
			if (current && value == current)
			{
				return;
			}

			// NICHT game::Dvar_SetString (0x14061ABF0) benutzen: die Funktion erwartet in
			// MW2CR 3 Werte (dvar, text, quelle). Mit nur 2 steht Muell als "quelle" in r8
			// -> Absturz 0xC0000005 beim Starten der Map (Stufe 6, Version 1).
			// Dvar_SetCommand nutzt h2-mod selbst (command.cpp) und ist sicher.
			game::Dvar_SetCommand(dvar->hash, "", value.data());
		}

		std::string get_string(game::dvar_t* dvar)
		{
			if (!dvar || !dvar->current.string)
			{
				return {};
			}

			return dvar->current.string;
		}

		void set_int(game::dvar_t* dvar, const int value)
		{
			if (dvar)
			{
				dvar->current.integer = value;
			}
		}

		int get_int(game::dvar_t* dvar)
		{
			return dvar ? dvar->current.integer : 0;
		}

		void set_bool(game::dvar_t* dvar, const bool value)
		{
			if (dvar)
			{
				dvar->current.enabled = value;
			}
		}

		bool get_bool(game::dvar_t* dvar)
		{
			return dvar ? dvar->current.enabled : false;
		}

		void set_state(const lobby_state new_state)
		{
			state = new_state;
			set_int(dv.state, static_cast<int>(new_state));
		}

		void set_message(const std::string& text)
		{
			set_string(dv.message, text);
			if (!text.empty())
			{
				console::info("[coop] %s\n", text.data());
			}
		}

		void clear_partner()
		{
			has_partner = false;
			partner = {};
			set_string(dv.partner_name, "");
			set_int(dv.partner_level, 0);
			set_bool(dv.partner_ready, false);
			set_bool(dv.partner_mapok, false);
		}

		// ---------- Text-Helfer ----------

		std::string clean_field(const std::string& input, const size_t max_len)
		{
			std::string out;
			for (const auto c : input)
			{
				if (out.size() >= max_len)
				{
					break;
				}

				const auto uc = static_cast<unsigned char>(c);
				if (c == '|' || uc < 0x20 || uc == 0x7F)
				{
					continue;
				}

				// Farbcodes ^1..^9 entfernen waere moeglich, Name bleibt aber wie im Spiel
				out.push_back(c);
			}

			return out;
		}

		std::vector<std::string> split(const std::string& text)
		{
			std::vector<std::string> parts;
			std::string current;
			for (const auto c : text)
			{
				if (c == '|')
				{
					parts.push_back(current);
					current.clear();
				}
				else
				{
					current.push_back(c);
				}
			}

			parts.push_back(current);
			return parts;
		}

		int to_int(const std::string& text, const int fallback = 0)
		{
			try
			{
				return std::stoi(text);
			}
			catch (...)
			{
				return fallback;
			}
		}

		std::string addr_to_string(const sockaddr_in& addr)
		{
			char buffer[INET_ADDRSTRLEN]{};
			inet_ntop(AF_INET, &addr.sin_addr, buffer, sizeof(buffer));
			return utils::string::va("%s:%d", buffer, ntohs(addr.sin_port));
		}

		bool same_addr(const sockaddr_in& a, const sockaddr_in& b)
		{
			return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
		}

		std::string my_name()
		{
			auto name = clean_field(get_string(dv.my_name), 32);
			if (name.empty())
			{
				name = "Spieler";
			}

			return name;
		}

		std::string current_map()
		{
			return clean_field(get_string(dv.lobby_map), 64);
		}

		std::string current_wave()
		{
			auto wave = clean_field(get_string(dv.lobby_wave), 8);
			return wave.empty() ? "1" : wave;
		}

		// ---------- Netzwerk ----------

		bool init_wsa()
		{
			if (wsa_ready)
			{
				return true;
			}

			WSADATA data{};
			if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
			{
				return false;
			}

			wsa_ready = true;
			return true;
		}

		void close_socket()
		{
			if (sock != INVALID_SOCKET)
			{
				closesocket(sock);
				sock = INVALID_SOCKET;
			}

			set_int(dv.bound_port, 0);
		}

		bool open_socket(const int port, const bool try_next_ports)
		{
			close_socket();

			if (!init_wsa())
			{
				set_message("Netzwerk konnte nicht gestartet werden (WSAStartup)");
				return false;
			}

			const auto tries = try_next_ports ? port_tries : 1;
			for (auto i = 0; i < tries; ++i)
			{
				const auto s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (s == INVALID_SOCKET)
				{
					set_message("UDP-Socket konnte nicht erstellt werden");
					return false;
				}

				u_long non_blocking = 1;
				ioctlsocket(s, FIONBIO, &non_blocking);

				// Windows meldet sonst bei UDP "Verbindung zurueckgesetzt", wenn der
				// Partner kurz weg ist (ICMP port unreachable)
				BOOL report_reset = FALSE;
				DWORD bytes = 0;
				WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &report_reset, static_cast<DWORD>(sizeof(report_reset)),
					nullptr, 0, &bytes, nullptr, nullptr);

				sockaddr_in addr{};
				addr.sin_family = AF_INET;
				addr.sin_addr.s_addr = htonl(INADDR_ANY);
				addr.sin_port = htons(static_cast<u_short>(port == 0 ? 0 : port + i));

				if (bind(s, reinterpret_cast<sockaddr*>(&addr), static_cast<int>(sizeof(addr))) == 0)
				{
					sockaddr_in bound{};
					int len = static_cast<int>(sizeof(bound));
					getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len);

					sock = s;
					set_int(dv.bound_port, ntohs(bound.sin_port));
					return true;
				}

				closesocket(s);
			}

			set_message(utils::string::va("Port %d-%d ist belegt", port, port + tries - 1));
			return false;
		}

		void send_text(const sockaddr_in& to, const std::string& text)
		{
			if (sock == INVALID_SOCKET)
			{
				return;
			}

			const auto packet = std::string(protocol_tag) + "|" + text;
			sendto(sock, packet.data(), static_cast<int>(packet.size()), 0,
				reinterpret_cast<const sockaddr*>(&to), static_cast<int>(sizeof(to)));
		}

		std::string build_state_packet()
		{
			// STATE|level|ready|mapok|map|wave|name
			return utils::string::va("STATE|%d|%d|%d|%s|%s|%s",
				get_int(dv.my_level),
				get_bool(dv.my_ready) ? 1 : 0,
				is_host ? 1 : (get_bool(dv.my_mapok) ? 1 : 0),
				current_map().data(),
				current_wave().data(),
				my_name().data());
		}

		void send_state()
		{
			if (!has_partner)
			{
				return;
			}

			send_text(partner, build_state_packet());
			last_state_sent = steady::now();
		}

		std::string find_local_ip()
		{
			if (!init_wsa())
			{
				return "?";
			}

			char host[256]{};
			if (gethostname(host, sizeof(host)) != 0)
			{
				return "?";
			}

			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_DGRAM;

			addrinfo* result = nullptr;
			if (getaddrinfo(host, nullptr, &hints, &result) != 0 || !result)
			{
				return "?";
			}

			std::string fallback;
			std::string best;
			for (auto* it = result; it; it = it->ai_next)
			{
				const auto* addr = reinterpret_cast<sockaddr_in*>(it->ai_addr);
				const auto ip = ntohl(addr->sin_addr.s_addr);
				if ((ip >> 24) == 127)
				{
					continue;
				}

				char buffer[INET_ADDRSTRLEN]{};
				inet_ntop(AF_INET, &addr->sin_addr, buffer, sizeof(buffer));

				const auto is_lan = (ip >> 24) == 10 || (ip >> 16) == 0xC0A8 ||
					((ip >> 20) == 0xAC1); // 10.x, 192.168.x, 172.16-31.x
				if (is_lan && best.empty())
				{
					best = buffer;
				}
				else if (fallback.empty())
				{
					fallback = buffer;
				}
			}

			freeaddrinfo(result);

			if (!best.empty())
			{
				return best;
			}

			return fallback.empty() ? "?" : fallback;
		}

		bool resolve(const std::string& input, sockaddr_in& out)
		{
			auto host = input;
			auto port = get_int(dv.port);
			if (port <= 0)
			{
				port = default_port;
			}

			const auto colon = input.find(':');
			if (colon != std::string::npos)
			{
				host = input.substr(0, colon);
				port = to_int(input.substr(colon + 1), port);
			}

			if (host.empty() || port <= 0 || port > 65535)
			{
				return false;
			}

			out = {};
			out.sin_family = AF_INET;
			out.sin_port = htons(static_cast<u_short>(port));

			if (inet_pton(AF_INET, host.data(), &out.sin_addr) == 1)
			{
				return true;
			}

			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_DGRAM;
			addrinfo* result = nullptr;
			if (getaddrinfo(host.data(), nullptr, &hints, &result) != 0 || !result)
			{
				return false;
			}

			out.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
			freeaddrinfo(result);
			return true;
		}

		// ---------- Lobby-Aktionen ----------

		void leave_lobby(const bool notify_partner)
		{
			if (notify_partner && has_partner)
			{
				send_text(partner, "BYE");
				send_text(partner, "BYE");
			}

			close_socket();
			clear_partner();
			is_host = false;
			ingame_mode = 0;
			set_int(dv.ingame, 0);
			{
				std::lock_guard _(net_mutex);
				inbox.clear();
				outbox.clear();
				seen_reliable.clear();
			}
			set_bool(dv.my_ready, false);
			set_state(state_idle);
		}

		void host_lobby()
		{
			if (!dv.state)
			{
				console::info("[coop] Spiel noch nicht fertig geladen\n");
				return;
			}

			leave_lobby(true);

			auto port = get_int(dv.port);
			if (port <= 0)
			{
				port = default_port;
			}

			if (!open_socket(port, true))
			{
				set_state(state_failed);
				return;
			}

			is_host = true;
			set_string(dv.local_ip, find_local_ip());
			set_state(state_host_waiting);
			set_message(utils::string::va("Lobby offen: %s:%d", get_string(dv.local_ip).data(),
				get_int(dv.bound_port)));
		}

		void join_lobby(const std::string& target)
		{
			if (!dv.state)
			{
				console::info("[coop] Spiel noch nicht fertig geladen\n");
				return;
			}

			leave_lobby(true);

			sockaddr_in addr{};
			if (!resolve(target, addr))
			{
				set_state(state_failed);
				set_message("Ungueltige Adresse: " + target);
				return;
			}

			if (!open_socket(0, false))
			{
				set_state(state_failed);
				return;
			}

			is_host = false;
			partner = addr;
			has_partner = false; // erst nach WELCOME
			set_string(dv.local_ip, find_local_ip());
			set_string(dv.lobby_map, "");
			set_string(dv.start_map, "");
			phase_started = steady::now();
			last_hello = {};
			set_string(dv.last_ip, target);
			set_state(state_connecting);
			set_message("Verbinde mit " + addr_to_string(addr) + " ...");
		}

		void request_start()
		{
			if (!is_host || state != state_host_full || !has_partner)
			{
				set_message("Start nur als Host mit verbundenem Partner moeglich");
				return;
			}

			if (current_map().empty())
			{
				set_message("Keine Map gewaehlt");
				return;
			}

			if (!get_bool(dv.partner_mapok))
			{
				set_message("Dem Partner fehlt die Map " + current_map());
				return;
			}

			if (!get_bool(dv.partner_ready))
			{
				set_message("Partner ist noch nicht bereit");
				return;
			}

			phase_started = steady::now();
			last_start_sent = {};
			set_state(state_starting);
			set_message("Starte " + current_map() + " ...");
		}

		void finish_start(const std::string& map, const std::string& wave)
		{
			set_string(dv.lobby_map, map);
			set_string(dv.lobby_wave, wave);
			set_string(dv.start_map, map); // coop_lobby.lua laedt die Map

			// Stufe 8: Verbindung bleibt offen, damit beide Welten synchron bleiben
			{
				std::lock_guard _(net_mutex);
				inbox.clear();
				outbox.clear();
				seen_reliable.clear();
			}

			ingame_mode = is_host ? 1 : 2;
			set_int(dv.ingame, ingame_mode);
			set_bool(dv.my_ready, false);
			last_recv = steady::now();
			set_state(state_ingame);
			set_message("Map " + map + " wird geladen (Koop als " + (is_host ? "Host" : "Client") + ")");
		}

		// ---------- Pakete ----------

		void apply_partner_state(const std::vector<std::string>& p, const size_t first)
		{
			// level|ready|mapok|map|wave|name ab Index first
			if (p.size() < first + 6)
			{
				return;
			}

			set_int(dv.partner_level, to_int(p[first]));
			set_bool(dv.partner_ready, p[first + 1] == "1");
			set_bool(dv.partner_mapok, p[first + 2] == "1");
			set_string(dv.partner_name, clean_field(p[first + 5], 32));

			if (!is_host)
			{
				// Map und Welle kommen immer vom Host
				set_string(dv.lobby_map, clean_field(p[first + 3], 64));
				set_string(dv.lobby_wave, clean_field(p[first + 4], 8));
			}
		}

		void handle_host_packet(const sockaddr_in& from, const std::vector<std::string>& p)
		{
			const auto& type = p[1];
			const auto from_partner = has_partner && same_addr(from, partner);

			if (type == "HELLO")
			{
				if (has_partner && !from_partner)
				{
					send_text(from, "FULL");
					return;
				}

				const auto is_new = !has_partner;
				partner = from;
				has_partner = true;
				last_recv = steady::now();

				// HELLO|level|ready|mapok|map|wave|name
				apply_partner_state(p, 2);
				set_state(state_host_full);

				send_text(partner, "WELCOME");
				send_state();

				if (is_new)
				{
					set_message(get_string(dv.partner_name) + " ist beigetreten (" + addr_to_string(from) + ")");
				}
				return;
			}

			if (!from_partner)
			{
				return;
			}

			last_recv = steady::now();

			if (type == "STATE")
			{
				apply_partner_state(p, 2);
			}
			else if (type == "BYE")
			{
				const auto name = get_string(dv.partner_name);
				clear_partner();
				set_state(state_host_waiting);
				set_message(name + " hat die Lobby verlassen");
			}
			else if (type == "STARTACK" && state == state_starting)
			{
				finish_start(current_map(), current_wave());
			}
		}

		void handle_client_packet(const sockaddr_in& from, const std::vector<std::string>& p)
		{
			if (!same_addr(from, partner))
			{
				return;
			}

			const auto& type = p[1];
			last_recv = steady::now();

			if (type == "WELCOME")
			{
				if (state == state_connecting)
				{
					has_partner = true;
					set_state(state_connected);
					set_message("Mit Host verbunden");
					send_state();
				}
			}
			else if (type == "FULL")
			{
				leave_lobby(false);
				set_state(state_failed);
				set_message("Die Lobby ist voll (2/2)");
			}
			else if (type == "STATE" && has_partner)
			{
				apply_partner_state(p, 2);
			}
			else if (type == "BYE")
			{
				leave_lobby(false);
				set_state(state_failed);
				set_message("Der Host hat die Lobby geschlossen");
			}
			else if (type == "START" && has_partner && p.size() >= 4 && state != state_ingame)
			{
				// START|map|wave
				const auto map = clean_field(p[2], 64);
				const auto wave = clean_field(p[3], 8);
				for (auto i = 0; i < 3; ++i)
				{
					send_text(partner, "STARTACK");
				}

				finish_start(map, wave.empty() ? "1" : wave);
			}
		}

		void push_inbox(std::string text)
		{
			std::lock_guard _(net_mutex);
			if (inbox.size() >= max_inbox)
			{
				inbox.pop_front();
			}

			inbox.emplace_back(std::move(text));
		}

		void send_ack(const std::uint32_t id)
		{
			send_text(partner, utils::string::va("A|%u", id));
		}

		// Pakete waehrend des Spiels: G (schnell), R (zuverlaessig), A (Bestaetigung), PING, BYE
		bool handle_ingame_packet(const sockaddr_in& from, const std::string& raw, const std::vector<std::string>& p)
		{
			if (state != state_ingame || !has_partner || !same_addr(from, partner))
			{
				return false;
			}

			const auto& type = p[1];
			last_recv = steady::now();

			if (type == "G")
			{
				// alles nach "H2COOP1|G|" ist der Text (darf selbst '|' enthalten)
				const auto offset = std::strlen(protocol_tag) + 3;
				if (raw.size() > offset)
				{
					push_inbox(raw.substr(offset));
				}
				return true;
			}

			if (type == "R" && p.size() >= 3)
			{
				const auto id = static_cast<std::uint32_t>(std::strtoul(p[2].data(), nullptr, 10));
				send_ack(id);

				{
					std::lock_guard _(net_mutex);
					if (std::find(seen_reliable.begin(), seen_reliable.end(), id) != seen_reliable.end())
					{
						return true; // schon zugestellt
					}

					seen_reliable.push_back(id);
					if (seen_reliable.size() > 512)
					{
						seen_reliable.pop_front();
					}
				}

				const auto offset = std::strlen(protocol_tag) + 3 + p[2].size() + 1;
				if (raw.size() > offset)
				{
					push_inbox(raw.substr(offset));
				}
				return true;
			}

			if (type == "A" && p.size() >= 3)
			{
				const auto id = static_cast<std::uint32_t>(std::strtoul(p[2].data(), nullptr, 10));
				std::lock_guard _(net_mutex);
				std::erase_if(outbox, [&](const reliable_msg& m)
				{
					return m.id == id;
				});
				return true;
			}

			if (type == "BYE")
			{
				push_inbox("BYE");
				set_message(get_string(dv.partner_name) + " hat das Spiel verlassen");
				has_partner = false;
				return true;
			}

			// PING, STATE, STARTACK usw. halten nur die Verbindung am Leben
			return true;
		}

		void ingame_frame()
		{
			const auto now = steady::now();

			if (now - last_ping >= ingame_ping_interval)
			{
				send_text(partner, "PING");
				last_ping = now;
			}

			std::vector<std::pair<std::uint32_t, std::string>> resend;
			{
				std::lock_guard _(net_mutex);
				std::erase_if(outbox, [&](const reliable_msg& m)
				{
					return now - m.first_sent >= reliable_give_up;
				});

				for (auto& m : outbox)
				{
					if (now - m.last_sent >= reliable_resend)
					{
						m.last_sent = now;
						resend.emplace_back(m.id, m.text);
					}
				}
			}

			for (const auto& [id, text] : resend)
			{
				send_text(partner, utils::string::va("R|%u|", id) + text);
			}
		}

		void receive_packets()
		{
			char buffer[2048];
			for (auto i = 0; i < 64 && sock != INVALID_SOCKET; ++i)
			{
				sockaddr_in from{};
				int from_len = static_cast<int>(sizeof(from));
				const auto len = recvfrom(sock, buffer, static_cast<int>(sizeof(buffer) - 1), 0,
					reinterpret_cast<sockaddr*>(&from), &from_len);

				if (len == SOCKET_ERROR)
				{
					const auto error = WSAGetLastError();
					if (error == WSAEWOULDBLOCK)
					{
						break;
					}

					continue; // z.B. WSAECONNRESET / WSAEMSGSIZE: Paket verwerfen
				}

				buffer[len] = 0;
				const auto parts = split(std::string(buffer, static_cast<size_t>(len)));
				if (parts.size() < 2 || parts[0] != protocol_tag)
				{
					continue;
				}

				if (handle_ingame_packet(from, std::string(buffer, static_cast<size_t>(len)), parts))
				{
					continue;
				}

				if (state == state_ingame)
				{
					continue; // fremde Pakete waehrend des Spiels ignorieren
				}

				if (is_host)
				{
					handle_host_packet(from, parts);
				}
				else
				{
					handle_client_packet(from, parts);
				}
			}
		}

		void lobby_frame()
		{
			if (sock == INVALID_SOCKET)
			{
				return;
			}

			receive_packets();

			if (sock == INVALID_SOCKET)
			{
				return;
			}

			const auto now = steady::now();

			if (state == state_connecting)
			{
				if (now - last_hello >= hello_interval)
				{
					// HELLO|level|ready|mapok|map|wave|name (Map/Welle leer, kommen vom Host)
					send_text(partner, utils::string::va("HELLO|%d|%d|%d|||%s",
						get_int(dv.my_level), get_bool(dv.my_ready) ? 1 : 0,
						get_bool(dv.my_mapok) ? 1 : 0, my_name().data()));
					last_hello = now;
				}

				if (now - phase_started >= connect_timeout)
				{
					const auto target = addr_to_string(partner);
					leave_lobby(false);
					set_state(state_failed);
					set_message("Keine Antwort von " + target +
						" - IP, Port und Firewall pruefen, Host muss die Lobby offen haben");
				}
				return;
			}

			if (state == state_ingame)
			{
				// waehrend des Spiels nie automatisch trennen: Map-Laden kann lange dauern
				if (has_partner)
				{
					ingame_frame();
				}
				return;
			}

			if (!has_partner)
			{
				return;
			}

			if (now - last_recv >= partner_timeout)
			{
				const auto name = get_string(dv.partner_name);
				if (is_host)
				{
					clear_partner();
					set_state(state_host_waiting);
					set_message("Verbindung zu " + name + " verloren");
				}
				else
				{
					leave_lobby(false);
					set_state(state_failed);
					set_message("Verbindung zum Host verloren");
				}
				return;
			}

			if (state == state_starting)
			{
				if (now - last_start_sent >= start_interval)
				{
					send_text(partner, "START|" + current_map() + "|" + current_wave());
					last_start_sent = now;
				}

				if (now - phase_started >= start_timeout)
				{
					set_state(state_host_full);
					set_message("Partner hat den Start nicht bestaetigt - nochmal versuchen");
				}
			}

			if (now - last_state_sent >= state_interval)
			{
				send_state();
			}
		}

		void register_dvars()
		{
			dv.state = dvars::register_int("coop_state", 0, 0, 10, 0, "Koop: Lobby-Status (nur lesen)");
			dv.message = dvars::register_string("coop_message", "", 0, "Koop: letzte Meldung");
			dv.port = dvars::register_int("coop_port", default_port, 1, 65535, game::DVAR_FLAG_SAVED,
				"Koop: UDP-Port der Lobby");
			dv.last_ip = dvars::register_string("coop_last_ip", "", game::DVAR_FLAG_SAVED,
				"Koop: zuletzt benutzte Host-Adresse");
			dv.bound_port = dvars::register_int("coop_bound_port", 0, 0, 65535, 0, "Koop: tatsaechlich benutzter Port");
			dv.local_ip = dvars::register_string("coop_local_ip", "", 0, "Koop: eigene LAN-IP");
			dv.partner_name = dvars::register_string("coop_partner_name", "", 0, "Koop: Name des Partners");
			dv.partner_level = dvars::register_int("coop_partner_level", 0, 0, 1000, 0, "Koop: Level des Partners");
			dv.partner_ready = dvars::register_bool("coop_partner_ready", false, 0, "Koop: Partner bereit");
			dv.partner_mapok = dvars::register_bool("coop_partner_mapok", false, 0, "Koop: Partner hat die Map");
			dv.lobby_map = dvars::register_string("coop_lobby_map", "", 0, "Koop: Map der Lobby");
			dv.lobby_wave = dvars::register_string("coop_lobby_wave", "1", 0, "Koop: Startwelle der Lobby");
			dv.start_map = dvars::register_string("coop_start_map", "", 0, "Koop: zu ladende Map (Startsignal)");
			dv.my_name = dvars::register_string("coop_my_name", "", 0, "Koop: eigener Name");
			dv.my_level = dvars::register_int("coop_my_level", 1, 0, 1000, 0, "Koop: eigenes Level");
			dv.my_ready = dvars::register_bool("coop_my_ready", false, 0, "Koop: selbst bereit");
			dv.my_mapok = dvars::register_bool("coop_my_mapok", false, 0, "Koop: Map installiert");
			dv.ingame = dvars::register_int("coop_ingame", 0, 0, 2, 0, "Koop: 0 aus, 1 Host, 2 Client (im Spiel)");
		}
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			// Stufe 1-5
			patch_return_zero(live_is_online_blocked);
			patch_return_zero(live_is_waiting_for_online_services);
			utils::hook::set<std::uint8_t>(lobby_session_dw_query, 0xEB);
			utils::hook::set<std::uint8_t>(lobby_session_dw_query + 1, 0x73);
			utils::hook::set<std::uint8_t>(lobby_host_timeout_check, 0xEB);
			utils::hook::call(menu12_open_coop_lobby, open_old_menu_stub);
			utils::hook::call(menu12_open_error_popmenu, open_old_menu_stub);

			// Stufe 6
			// Dvars erst im ersten Frame anlegen (wie loadscreen.cpp). In post_unpack ist der
			// Speicher fuer Text-Dvars noch nicht bereit -> Absturz 0xC0000005 beim Spielstart
			scheduler::once([]()
			{
				register_dvars();
				scheduler::loop(lobby_frame, scheduler::pipeline::main, 50ms);
			}, scheduler::pipeline::main);

			command::add("coop_host", []()
			{
				host_lobby();
			});

			command::add("coop_join", [](const command::params& params)
			{
				if (params.size() < 2)
				{
					console::info("Benutzung: coop_join <ip[:port]>\n");
					return;
				}

				join_lobby(params.join(1));
			});

			command::add("coop_leave", []()
			{
				leave_lobby(true);
				set_message("");
			});

			command::add("coop_start", []()
			{
				request_start();
			});

			// ---------- Stufe 8: GSC-Schnittstelle fuer scripts/coop.gsc ----------
			gsc::add_function("coopmode", []()
			{
				game::Scr_AddInt(state == state_ingame ? ingame_mode : 0);
			});

			gsc::add_function("coopconnected", []()
			{
				const auto ok = state == state_ingame && has_partner &&
					steady::now() - last_recv < ingame_alive_window;
				game::Scr_AddInt(ok ? 1 : 0);
			});

			gsc::add_function("coopname", []()
			{
				auto name = get_string(dv.partner_name);
				if (name.empty())
				{
					name = "Partner";
				}

				game::Scr_AddString(name.data());
			});

			gsc::add_function("coopsend", []()
			{
				const auto* text = game::Scr_GetString(0);
				if (state != state_ingame || !has_partner || !text)
				{
					return;
				}

				std::string payload = text;
				if (payload.size() > max_payload)
				{
					payload.resize(max_payload);
				}

				send_text(partner, "G|" + payload);
			});

			gsc::add_function("coopsendreliable", []()
			{
				const auto* text = game::Scr_GetString(0);
				if (state != state_ingame || !has_partner || !text)
				{
					return;
				}

				std::string payload = text;
				if (payload.size() > max_payload)
				{
					payload.resize(max_payload);
				}

				const auto now = steady::now();
				std::uint32_t id;
				{
					std::lock_guard _(net_mutex);
					id = next_reliable_id++;
					outbox.push_back({id, payload, now, now});
				}

				send_text(partner, utils::string::va("R|%u|", id) + payload);
			});

			gsc::add_function("coopreceive", []()
			{
				if (state == state_ingame && sock != INVALID_SOCKET)
				{
					receive_packets(); // sofort abholen, nicht erst im naechsten 50-ms-Takt
				}

				std::string text;
				{
					std::lock_guard _(net_mutex);
					if (!inbox.empty())
					{
						text = std::move(inbox.front());
						inbox.pop_front();
					}
				}

				game::Scr_AddString(text.data());
			});

			command::add("coop_status", []()
			{
				console::info("[coop] Status %d, Host %d, Port %d, IP %s\n", get_int(dv.state), is_host ? 1 : 0,
					get_int(dv.bound_port), get_string(dv.local_ip).data());
				console::info("[coop] Partner: %s (Level %d, bereit %d, Map da %d) %s\n",
					get_string(dv.partner_name).data(), get_int(dv.partner_level),
					get_bool(dv.partner_ready) ? 1 : 0, get_bool(dv.partner_mapok) ? 1 : 0,
					has_partner ? addr_to_string(partner).data() : "-");
				console::info("[coop] Map: %s, Welle %s, Meldung: %s\n", current_map().data(),
					current_wave().data(), get_string(dv.message).data());
			});

			console::info("[coop] Koop-Lobby + Welt-Sync (Stufe 8) bereit\n");
		}

		void pre_destroy() override
		{
			// beim Beenden nur noch den Partner informieren, keine Dvars mehr anfassen
			if (has_partner)
			{
				send_text(partner, "BYE");
			}

			if (sock != INVALID_SOCKET)
			{
				closesocket(sock);
				sock = INVALID_SOCKET;
			}
		}
	};
}

REGISTER_COMPONENT(coop_offline::component)
