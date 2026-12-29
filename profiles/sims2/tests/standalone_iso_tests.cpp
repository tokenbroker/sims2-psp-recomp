#include "display/standalone_iso.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> make_iso(const std::string &identity) {
    std::vector<std::uint8_t> image(19 * 2048);
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) image[offset + i] = std::uint8_t(value >> (8 * i));
    };
    const auto pvd = 16 * 2048;
    image[pvd] = 1;
    image[pvd + 6] = 1;
    std::copy_n("CD001", 5, image.begin() + pvd + 1);
    image[pvd + 156] = 34;
    put32(pvd + 158, 17);
    put32(pvd + 166, 2048);
    const std::string name = "UMD_DATA.BIN;1";
    const auto root = 17 * 2048;
    image[root] = 48;
    image[root + 32] = std::uint8_t(name.size());
    put32(root + 2, 18);
    put32(root + 10, std::uint32_t(identity.size()));
    std::copy(name.begin(), name.end(), image.begin() + root + 33);
    std::copy(identity.begin(), identity.end(), image.begin() + 18 * 2048);
    return image;
}

void write_bytes(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    if (!output) throw std::runtime_error("Cannot write fixture file");
}

void set_env(const char *name, const char *value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value && *value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

struct TempDir {
    std::filesystem::path root;
    TempDir() {
        root = std::filesystem::temp_directory_path() /
            ("sims2-standalone-iso-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};
} // namespace

int main() {
    using namespace sims2::display;
    try {
        TempDir temp;
        const auto folder = temp.root / "game-dir";
        const auto external = temp.root / "external-isos";
        const auto config_dir = temp.root / "config";
        std::filesystem::create_directories(folder);
        std::filesystem::create_directories(external);

        // 1. Config path follows SIMS2_SETTINGS_PATH parent and SIMS2_ISO_CONFIG override.
        const auto fake_settings = config_dir / "settings.ini";
        const auto fake_settings_str = fake_settings.string();
        set_env("SIMS2_ISO_CONFIG", nullptr);
        set_env("SIMS2_SETTINGS_PATH", fake_settings_str.c_str());
        if (standalone_iso_config_path() != config_dir / "standalone-iso.txt")
            throw std::runtime_error("standalone_iso_config_path did not follow SIMS2_SETTINGS_PATH");
        const auto explicit_config = temp.root / "custom-iso.txt";
        const auto explicit_config_str = explicit_config.string();
        set_env("SIMS2_ISO_CONFIG", explicit_config_str.c_str());
        if (standalone_iso_config_path() != explicit_config)
            throw std::runtime_error("standalone_iso_config_path ignored SIMS2_ISO_CONFIG");
        set_env("SIMS2_ISO_CONFIG", nullptr);

        // 2. Round-trip save/load including spaces and UTF-8 characters.
        const auto config_path = config_dir / "standalone-iso.txt";
        const auto unicode_iso = external / std::filesystem::path(u8"The Sims 2 caf\u00e9.iso");
        std::string error;
        if (!save_iso_path(config_path, unicode_iso, error))
            throw std::runtime_error("save_iso_path failed: " + error);
        const auto loaded = load_saved_iso(config_path);
        if (!loaded || *loaded != unicode_iso)
            throw std::runtime_error("load_saved_iso did not round-trip UTF-8 path with spaces");

        // 3. Manual edit resilience: UTF-8 BOM, whitespace, surrounding quotes.
        {
            std::ofstream manual(config_path, std::ios::binary | std::ios::trunc);
            const auto u8 = unicode_iso.u8string();
            manual << "\xEF\xBB\xBF  \"";
            manual.write(reinterpret_cast<const char *>(u8.data()), std::streamsize(u8.size()));
            manual << "\"  \r\n";
        }
        const auto manual_loaded = load_saved_iso(config_path);
        if (!manual_loaded || *manual_loaded != unicode_iso)
            throw std::runtime_error("load_saved_iso failed on BOM/quoted path");
        std::filesystem::remove(config_path);

        // 4. Empty folder and unrelated ISO handling.
        if (has_local_iso_files(folder))
            throw std::runtime_error("Empty folder reported local ISO files");
        if (find_single_local_iso(folder).has_value())
            throw std::runtime_error("Empty folder returned an ISO");

        const auto invalid_iso = folder / "other_game.iso";
        write_bytes(invalid_iso, make_iso("OTHER-9999|synthetic"));
        if (!has_local_iso_files(folder))
            throw std::runtime_error("Folder with ISO file did not report has_local_iso_files");
        if (find_single_local_iso(folder).has_value())
            throw std::runtime_error("Unsupported ISO was auto-selected");

        // 5. Single valid USA ISO alongside an unsupported ISO is auto-selected.
        const auto local_usa = folder / "The Sims 2 USA.iso";
        write_bytes(local_usa, make_iso("ULUS-10031|synthetic"));
        const auto found_usa = find_single_local_iso(folder);
        if (!found_usa || found_usa->path != local_usa || found_usa->europe)
            throw std::runtime_error("Single valid USA ISO was not auto-detected");

        // 6. Saved valid Europe ISO takes priority over a single local USA ISO.
        const auto ext_eu = external / "The Sims 2 Europe.ISO";
        write_bytes(ext_eu, make_iso("ULES-00211|synthetic"));
        if (!save_iso_path(config_path, ext_eu, error))
            throw std::runtime_error("Failed to save EU ISO path: " + error);
        const auto resolved_saved = resolve_standalone_iso(folder, config_path);
        if (!resolved_saved || resolved_saved->path != ext_eu || !resolved_saved->europe)
            throw std::runtime_error("Saved valid EU ISO did not take priority over local USA ISO");

        // 7. Missing saved ISO falls back cleanly to single local USA ISO.
        std::filesystem::remove(ext_eu);
        const auto resolved_fallback = resolve_standalone_iso(folder, config_path);
        if (!resolved_fallback || resolved_fallback->path != local_usa || resolved_fallback->europe)
            throw std::runtime_error("Missing saved ISO did not fall back to single local USA ISO");

        // 8. Invalid saved ISO also falls back cleanly to single local USA ISO.
        write_bytes(ext_eu, make_iso("OTHER-0000|synthetic"));
        const auto resolved_invalid_fallback = resolve_standalone_iso(folder, config_path);
        if (!resolved_invalid_fallback || resolved_invalid_fallback->path != local_usa || resolved_invalid_fallback->europe)
            throw std::runtime_error("Invalid saved ISO did not fall back to single local USA ISO");

        // 9. Two valid supported ISOs in folder are ambiguous (returns nullopt so picker opens).
        const auto local_eu = folder / "The Sims 2 EU.ISO";
        write_bytes(local_eu, make_iso("ULES-00211|synthetic"));
        if (find_single_local_iso(folder).has_value())
            throw std::runtime_error("Ambiguous pair of supported ISOs was auto-selected");
        if (resolve_standalone_iso(folder, config_path).has_value())
            throw std::runtime_error("Ambiguous local ISOs with invalid saved path did not return nullopt");

        // 10. Single uppercase .ISO Europe file works.
        std::filesystem::remove(local_usa);
        const auto found_eu = find_single_local_iso(folder);
        if (!found_eu || found_eu->path != local_eu || !found_eu->europe)
            throw std::runtime_error("Single uppercase .ISO Europe file was not detected");

        // 11. Clean portable-host setup detection (read_json_string_field + clean_host_needs_setup).
        const auto clean_dir = temp.root / "clean-install";
        const auto clean_backend = clean_dir / "sims2_probe.exe";
        std::filesystem::create_directories(clean_dir);
        if (clean_host_needs_setup(clean_dir, clean_dir, clean_backend))
            throw std::runtime_error("Non-portable install should not trigger clean host setup");
        std::filesystem::create_directories(clean_dir / "host");
        {
            std::ofstream manifest(clean_dir / "host/host-manifest.json", std::ios::binary);
            manifest << "{\n  \"host_fingerprint\": \"abc123\"\n}\n";
        }
        if (!clean_host_needs_setup(clean_dir, clean_dir, clean_backend))
            throw std::runtime_error("Clean install without runtime-build.json should require setup");
        {
            std::ofstream stamp(clean_dir / "runtime-build.json", std::ios::binary);
            stamp << "{\"host_fingerprint\": \"stale999\"}\n";
        }
        if (!clean_host_needs_setup(clean_dir, clean_dir, clean_backend))
            throw std::runtime_error("Stale host_fingerprint should require setup");
        {
            std::ofstream stamp(clean_dir / "runtime-build.json", std::ios::binary);
            stamp << "{\"host_fingerprint\": \"abc123\"}\n";
        }
        if (!clean_host_needs_setup(clean_dir, clean_dir, clean_backend))
            throw std::runtime_error("Missing sims2_probe.exe should require setup");
        for (const auto *name : {"sims2_probe.exe", "SDL3.dll", "avcodec-61.dll", "avutil-59.dll"}) {
            std::ofstream f(clean_dir / name, std::ios::binary);
            f << "stub";
        }
        if (clean_host_needs_setup(clean_dir, clean_dir, clean_backend))
            throw std::runtime_error("Up-to-date clean install should not require setup");

        set_env("SIMS2_SETTINGS_PATH", nullptr);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
