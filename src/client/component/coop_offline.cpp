#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "game/game.hpp"

#include "command.hpp"
#include "console.hpp"
#include "game/dvars.hpp"
#include "scheduler.hpp"

#include <utils/hook.hpp>

// coop_offline: Stufe 5 fuer den Koop-Fork (h2-mod-koop)
//
// Problem: startPrivateListen bricht mit "Dienst nicht verfuegbar / Fehlercode 26" ab,
// weil h2-mod den Battle.net-Dienst abschaltet und das Spiel dadurch nie bei
// Demonware angemeldet ist.
//
// Gefundene Kette im MW2CR-Dump (gleicher Build wie h2-mod develop 1bba393):
//   0x1406F95F0  Live_IsUserSignedInToDemonware(controller)
//                -> true nur wenn Status [0x14D082584] == 7 und [0x14D082595] == 0
//   0x140632B00  Live_IsWaitingForOnlineServices(controller) = !SignedIn
//   0x140705CD0  Live_IsOnlineBlocked(controller)  -> 1 = "offline"
//   0x140631C70  Live_UserCanPlayOnline(controller, int* reason)
//                -> ruft 0x140705CD0, bei 1: reason = 9, return false
//   0x1403D6ED0  startPrivateListen-Logik: bei false -> 0x1407059E0(controller, 9, 1, 0)
//   0x1407059E0  Fehler-Popup, reason 9 -> 0x1406065F0 -> "Dienst nicht verfuegbar"
//
// Stufe 2 (nach Test: "Error: XBOXLIVE_LIVEERROR"):
//   0x1405CE7B0  Lobby-Sitzung anlegen (wird pro Lobby-Slot aufgerufen)
//     0x1405CE80D  call 0x1406FDEE0  -> fragt den Demonware-Lobbydienst; ohne DW = Fehler
//     0x1405CE8E7  -> "XBOXLIVE_LIVEERROR"
//     0x1405CE882  Erfolgszweig: Sitzung lokal anlegen (Weg, den das Spiel ohne DW-Objekt
//                  ueber den stillgelegten Check 0x1407058A0 nehmen wuerde)
//   Patch: an 0x1405CE80D direkt in den Erfolgszweig springen (EB 73 = jmp +0x73).
//
// Stufe 3 (nach Test: "COOP_HOSTTIMEOUT"):
//   0x1403DA790  Lobby-Frame: wenn coop_matching_type_search (Dvar 0x141EACF80) aus ist,
//                die Sitzung aktiv ist, aber [sitzung+0x68] (von Demonware bestaetigt)
//                nach 12 s (0x2EE0 ms) nicht gesetzt ist -> COOP_HOSTTIMEOUT
//   0x1403DA80F  jne 0x1403DA84A (75 39) -> jmp (EB 39): Timeout ueberspringen
//
// Stufe 4 (nach Test: Musik aus, sonst passiert nichts):
//   startPrivateListen endet mit UI_SetActiveMenu(0, 12) (0x1405F4230).
//   Menue 12 oeffnet die LUI-Seite "coop_lobby" (0x1405F4855). Diese Seite gibt es in
//   MW2CR nicht mehr -> nichts wird angezeigt. Die neue Seite liegt in
//   ui_scripts/coop_lobby/__init__.lua. Damit sie den Status anzeigen kann,
//   schreibt diese Komponente zwei Dvars:
//     coop_lobby_active   1 = private Lobby laeuft (Byte 0x14CE072E4)
//     coop_lobby_members  Anzahl Lobby-Mitglieder (0x1405CDBC0 auf Sitzung 0x142049418)
//   coopLaunch (0x1403D3F70) setzt nur das Start-Flag 0x142049407, wenn die Lobby laeuft.
//
// Stufe 5 (nach Test: Musik aus, endloses Laden):
//   Menue 12 (0x1405F4816) ruft an 0x1405F4863 Menus_OpenByName(uiContext, "coop_lobby")
//   (0x140603770) auf - das ist das ALTE Menuesystem (menudef), nicht LUI. Laut
//   flowmanager.lua (openOldMenu) wird LUI dabei abgeschaltet (SetLuiInUse false).
//   Ein altes Menue "coop_lobby" gibt es nicht -> leerer Bildschirm, keine Eingabe.
//   Fix: beide Aufrufe (0x1405F4863 "coop_lobby", 0x1405F4889 "error_popmenu_lobby")
//   auf open_old_menu_stub umbiegen, der stattdessen die LUI-Seite oeffnet.
//
// Stufe 1 patcht nur die beiden "Online gesperrt / warte auf Dienst"-Pruefungen.
// Live_IsUserSignedInToDemonware bleibt unveraendert (22 Aufrufer), damit das Spiel
// keine echten Demonware-Anfragen startet.

namespace coop_offline
{
	namespace
	{
		constexpr auto live_is_online_blocked = 0x140705CD0;
		constexpr auto live_is_waiting_for_online_services = 0x140632B00;

		constexpr auto lobby_session_dw_query = 0x1405CE80D;

		constexpr auto lobby_host_timeout_check = 0x1403DA80F;

		constexpr auto dw_status = 0x14D082584;   // int, 7 = verbunden
		constexpr auto dw_blocked = 0x14D082595;  // bool

		constexpr auto ui_set_active_menu = 0x1405F4230;   // (localClient, menu)
		constexpr auto ui_menu_coop_lobby = 12;
		constexpr auto lobby_session_ptr = 0x142049418;    // Zeiger auf Lobby-Sitzung
		constexpr auto lobby_member_count = 0x1405CDBC0;   // int(session)
		constexpr auto private_listen_active = 0x14CE072E4; // bool

		game::dvar_t* coop_lobby_active = nullptr;
		game::dvar_t* coop_lobby_members = nullptr;

		void update_lobby_dvars()
		{
			if (!coop_lobby_active || !coop_lobby_members)
			{
				return;
			}

			const auto active = *reinterpret_cast<std::uint8_t*>(private_listen_active) != 0;
			auto members = 0;

			const auto session = *reinterpret_cast<std::uint8_t**>(lobby_session_ptr);
			if (active && session && session[0x10])
			{
				members = utils::hook::invoke<int>(lobby_member_count, session);
			}

			coop_lobby_active->current.enabled = active;
			coop_lobby_members->current.integer = members;
		}

		constexpr auto menu12_open_coop_lobby = 0x1405F4863;     // call Menus_OpenByName
		constexpr auto menu12_open_error_popmenu = 0x1405F4889;  // call Menus_OpenByName

		void open_old_menu_stub(void* /*ui_context*/, const char* name)
		{
			if (name && name == "coop_lobby"s)
			{
				console::info("[coop] Oeffne LUI-Seite coop_lobby\n");
				game::LUI_OpenMenu(0, "coop_lobby", 0, 0, 0);
				return;
			}

			// error_popmenu_lobby gibt es als altes Menue ebenfalls nicht
			console::info("[coop] Altes Menue '%s' uebersprungen\n", name ? name : "?");
		}

		void patch_return_zero(const size_t address)
		{
			// xor eax, eax ; ret
			const std::uint8_t code[] = {0x31, 0xC0, 0xC3};
			utils::hook::copy(address, code, sizeof(code));
		}
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			patch_return_zero(live_is_online_blocked);
			patch_return_zero(live_is_waiting_for_online_services);

			// jmp short 0x1405CE882 (Lobby-Sitzung ohne Demonware anlegen)
			utils::hook::set<std::uint8_t>(lobby_session_dw_query, 0xEB);
			utils::hook::set<std::uint8_t>(lobby_session_dw_query + 1, 0x73);

			console::info("[coop] Lobby-Sitzung ohne Demonware aktiviert\n");

			// jne -> jmp: kein COOP_HOSTTIMEOUT, wenn Demonware die Sitzung nicht bestaetigt
			utils::hook::set<std::uint8_t>(lobby_host_timeout_check, 0xEB);
			console::info("[coop] Online-Pruefungen fuer den Koop ueberbrueckt\n");

			// Menue 12: statt altem menudef "coop_lobby" die LUI-Seite oeffnen
			utils::hook::call(menu12_open_coop_lobby, open_old_menu_stub);
			utils::hook::call(menu12_open_error_popmenu, open_old_menu_stub);

			coop_lobby_active = dvars::register_bool("coop_lobby_active", false, 0,
				"Koop: private Lobby laeuft (nur lesen)");
			coop_lobby_members = dvars::register_int("coop_lobby_members", 0, 0, 16, 0,
				"Koop: Anzahl Lobby-Mitglieder (nur lesen)");

			scheduler::loop(update_lobby_dvars, scheduler::pipeline::main, 250ms);

			command::add("coop_status", []()
			{
				const auto status = *reinterpret_cast<int*>(dw_status);
				const auto blocked = *reinterpret_cast<std::uint8_t*>(dw_blocked);
				console::info("[coop] Demonware-Status: %d (7 = verbunden), gesperrt: %d\n", status, blocked);

				update_lobby_dvars();
				console::info("[coop] Lobby aktiv: %d, Mitglieder: %d\n",
					coop_lobby_active ? coop_lobby_active->current.enabled : 0,
					coop_lobby_members ? coop_lobby_members->current.integer : 0);
			});

			// Lobby-Seite erneut oeffnen, falls sie geschlossen wurde
			command::add("coop_lobby", []()
			{
				game::LUI_OpenMenu(0, "coop_lobby", 0, 0, 0);
			});

			command::add("coop_host", []()
			{
				console::info("[coop] Starte private Lobby mit Listen-Server...\n");
				command::execute("startPrivateListen", false);
			});
		}
	};
}

REGISTER_COMPONENT(coop_offline::component)
