#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "game/game.hpp"

#include "command.hpp"
#include "console.hpp"

#include <utils/hook.hpp>

// coop_offline: Stufe 1 fuer den Koop-Fork (h2-mod-koop)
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
// Diese Stufe patcht nur die beiden "Online gesperrt / warte auf Dienst"-Pruefungen.
// Live_IsUserSignedInToDemonware bleibt unveraendert (22 Aufrufer), damit das Spiel
// keine echten Demonware-Anfragen startet.

namespace coop_offline
{
	namespace
	{
		constexpr auto live_is_online_blocked = 0x140705CD0;
		constexpr auto live_is_waiting_for_online_services = 0x140632B00;

		constexpr auto dw_status = 0x14D082584;   // int, 7 = verbunden
		constexpr auto dw_blocked = 0x14D082595;  // bool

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

			console::info("[coop] Online-Pruefungen fuer den Koop ueberbrueckt\n");

			command::add("coop_status", []()
			{
				const auto status = *reinterpret_cast<int*>(dw_status);
				const auto blocked = *reinterpret_cast<std::uint8_t*>(dw_blocked);
				console::info("[coop] Demonware-Status: %d (7 = verbunden), gesperrt: %d\n", status, blocked);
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
