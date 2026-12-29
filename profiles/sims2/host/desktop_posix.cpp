#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <unistd.h>
#include "display/disc_region.hpp"
#include "display/standalone_iso.hpp"

int main(int argc, char **argv) {
    const auto folder = std::filesystem::canonical("/proc/self/exe").parent_path();
    const auto backend = folder / "sims2_probe";
    if (argc == 2 && std::string_view(argv[1]) == "--check")
        return std::filesystem::is_regular_file(backend) ? 0 : 1;
    if (argc == 2 && std::string_view(argv[1]) == "--has-iso") {
        if (const char *env_iso = std::getenv("SIMS2_ISO"); env_iso && *env_iso != '\0') {
            try { (void)sims2::display::european_disc(env_iso); return 0; }
            catch (const std::exception &) { return 1; }
        }
        return sims2::display::resolve_standalone_iso(folder, sims2::display::standalone_iso_config_path()) ? 0 : 1;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--check-disc") {
        try {
            const bool europe = sims2::display::european_disc(argv[2]);
#if defined(SIMS2_EUROPE)
            if (!europe) return 2;
#else
            if (europe) return 2;
#endif
        } catch (const std::exception &) { return 2; }
        return std::filesystem::is_regular_file(backend) ? 0 : 1;
    }
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
        std::cout << "Usage: sims2 [path/to/game.iso]\n"
                     "       sims2 <BOOT.BIN> <path/to/game.iso>\n"
                     "Place your supported ISO next to sims2 or pass its path once to remember it.\n"
                     "Press F1 (or L3+R3 on controller) in-game for settings and key mapping.\n";
        return 0;
    }

    std::filesystem::path boot_path = folder / "game" / "PSP_GAME" / "SYSDIR" / "BOOT.BIN";
    std::filesystem::path iso_path;
    const auto iso_config = sims2::display::standalone_iso_config_path();
    bool europe = false;

    if (argc == 3 && std::string_view(argv[1]) != "--iso") {
        boot_path = argv[1];
        iso_path = argv[2];
    } else if ((argc == 3 && std::string_view(argv[1]) == "--iso") || argc == 2) {
        const std::string_view candidate = argc == 3 ? argv[2] : argv[1];
        if (argc == 2 && candidate.starts_with("--")) {
            std::cerr << "Unknown option: " << candidate << "\nRun sims2 --help for usage.\n";
            return 2;
        }
        iso_path = candidate;
        try { europe = sims2::display::european_disc(iso_path); }
        catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
#if defined(SIMS2_EUROPE)
        if (!europe) {
            std::cerr << "This build only includes the European (ULES-00211) runtime.\n";
            return 1;
        }
#else
        if (europe) {
            std::cerr << "This build only includes the USA (ULUS-10031) runtime.\n";
            return 1;
        }
#endif
        std::string ignored;
        (void)sims2::display::save_iso_path(iso_config, iso_path, ignored);
    } else if (argc == 1) {
        if (const char *env_iso = std::getenv("SIMS2_ISO"); env_iso && *env_iso != '\0') {
            iso_path = env_iso;
            try { europe = sims2::display::european_disc(iso_path); }
            catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
        } else if (const auto resolved = sims2::display::resolve_standalone_iso(folder, iso_config)) {
            iso_path = resolved->path;
            europe = resolved->europe;
        } else {
            std::cerr << "Usage: sims2 [path/to/game.iso]\n"
                         "Place your supported USA ULUS-10031 or Europe ULES-00211 ISO next to sims2,\n"
                         "or pass its path once to remember it.\n";
            return 2;
        }
#if defined(SIMS2_EUROPE)
        if (!europe) {
            std::cerr << "This build only includes the European (ULES-00211) runtime.\n";
            return 1;
        }
#else
        if (europe) {
            std::cerr << "This build only includes the USA (ULUS-10031) runtime.\n";
            return 1;
        }
#endif
    } else {
        std::cerr << "Usage: sims2 [path/to/game.iso]\n";
        return 2;
    }

    setenv("SIMS2_WINDOW", "1", 1);
    for (auto name :
         {"SIMS2_STOP_AFTER_FRAMES", "SIMS2_INPUT_SCRIPT", "SIMS2_LIVE_INPUT", "SIMS2_STATE_JSON",
          "SIMS2_CAPTURE_BMP", "SIMS2_CAPTURE_LAST_BMP", "SIMS2_SAVE_SLOT", "SIMS2_PACE", "SIMS2_AUDIO",
          "SIMS2_AUDIO_SILENT", "SIMS2_FRAME_CSV", "SIMS2_TRACE_UI", "SIMS2_TRACE_UI_US", "SIMS2_TIMING_TRACE", "SIMS2_EXPERIMENTAL_RENDER_HZ", "PSPRECOMP_HLE_REGISTRY"})
        unsetenv(name);
    // Generated guest functions may have large native frames.
    rlimit stack{};
    if (getrlimit(RLIMIT_STACK, &stack) == 0) {
        stack.rlim_cur = std::min(rlim_t(64 * 1024 * 1024), stack.rlim_max);
        setrlimit(RLIMIT_STACK, &stack);
    }
    const std::string boot_arg = boot_path.string();
    const std::string iso_arg = iso_path.string();
    execl(backend.c_str(), backend.c_str(), boot_arg.c_str(), iso_arg.c_str(), "--max-dispatches", "unlimited", nullptr);
    std::cerr << "Cannot start sims2_probe\n";
    return 1;
}
