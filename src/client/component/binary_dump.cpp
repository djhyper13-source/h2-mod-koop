#include <std_include.hpp>
#include "loader/component_loader.hpp"

#include "command.hpp"
#include "console.hpp"

#include <utils/io.hpp>

// Konsolenbefehl "dump_binary":
// Schreibt die entschlüsselte Spiel-Exe aus dem Speicher als Datei
// nach <Spielordner>/h2_dump/MW2CR_dump.exe.
// Nur zum Analysieren (Online-Check, Server-Funktionen für Koop).
namespace binary_dump
{
	namespace
	{
		constexpr std::uintptr_t image_base = 0x140000000;

		// Liest Speicher seitenweise; nicht lesbare Seiten werden mit 0 gefüllt
		void safe_copy(std::string& out, const std::uintptr_t start, const std::size_t size)
		{
			const auto offset = out.size();
			out.resize(offset + size, '\0');

			auto current = start;
			const auto end = start + size;

			while (current < end)
			{
				MEMORY_BASIC_INFORMATION mbi{};
				if (!VirtualQuery(reinterpret_cast<void*>(current), &mbi, sizeof(mbi)))
				{
					break;
				}

				const auto region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
				const auto chunk_end = std::min(region_end, end);

				const auto readable = mbi.State == MEM_COMMIT &&
					!(mbi.Protect & PAGE_GUARD) && !(mbi.Protect & PAGE_NOACCESS);

				if (readable)
				{
					std::memcpy(&out[offset + (current - start)],
						reinterpret_cast<void*>(current), chunk_end - current);
				}

				current = chunk_end;
			}
		}

		void dump_binary()
		{
			const auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(image_base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			{
				console::error("dump_binary: kein gueltiges Image bei 0x140000000\n");
				return;
			}

			const auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(image_base + dos->e_lfanew);
			const auto header_size = nt->OptionalHeader.SizeOfHeaders;
			const auto section_count = nt->FileHeader.NumberOfSections;

			std::string data{};
			safe_copy(data, image_base, header_size);

			auto* out_nt = reinterpret_cast<PIMAGE_NT_HEADERS>(&data[dos->e_lfanew]);
			auto* out_sections = IMAGE_FIRST_SECTION(out_nt);

			const auto file_align = out_nt->OptionalHeader.FileAlignment
				? out_nt->OptionalHeader.FileAlignment : 0x200;

			for (auto i = 0; i < section_count; ++i)
			{
				auto& section = out_sections[i];

				std::size_t size = section.Misc.VirtualSize;
				// .data ist zur Laufzeit riesig (Spielspeicher) -> nur den Originalteil
				if (std::strncmp(reinterpret_cast<const char*>(section.Name), ".data", 8) == 0)
				{
					size = section.SizeOfRawData;
				}

				// Auf Dateiausrichtung auffüllen
				while (data.size() % file_align) data.push_back('\0');

				section.PointerToRawData = static_cast<DWORD>(data.size());
				section.SizeOfRawData = static_cast<DWORD>((size + file_align - 1) / file_align * file_align);

				safe_copy(data, image_base + section.VirtualAddress, size);
				data.resize(section.PointerToRawData + section.SizeOfRawData, '\0');
			}

			const auto path = "h2_dump/MW2CR_dump.exe";
			if (!utils::io::write_file(path, data, false))
			{
				console::error("dump_binary: Datei konnte nicht geschrieben werden\n");
				return;
			}

			console::info("dump_binary: %s geschrieben (%zu Bytes)\n", path, data.size());
		}
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			command::add("dump_binary", []()
			{
				dump_binary();
			});
		}
	};
}

REGISTER_COMPONENT(binary_dump::component)
