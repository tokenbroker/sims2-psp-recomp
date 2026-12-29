#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "display/backend_selection.hpp"
#include "display/disc_region.hpp"
#include "display/standalone_iso.hpp"

namespace {
std::wstring quote(const std::wstring &value) {
    std::wstring result = L"\"";
    unsigned slashes = 0;
    for (const auto c : value) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'\"' ? slashes * 2 + 1 : slashes, L'\\');
        result += c; slashes = 0;
    }
    result.append(slashes * 2, L'\\');
    return result + L'\"';
}
std::wstring widen_utf8(std::string_view text) {
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    if (needed <= 0) return std::wstring(text.begin(), text.end());
    std::wstring result(std::size_t(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), needed);
    return result;
}
int fail(const std::wstring &message) {
    MessageBoxW(nullptr, message.c_str(), L"The Sims 2 PSP", MB_OK | MB_ICONERROR);
    return 1;
}
struct ArgvGuard {
    LPWSTR *ptr{};
    ~ArgvGuard() { if (ptr) LocalFree(ptr); }
};
bool runtime_files_present(const std::filesystem::path &backend) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(backend, error)) return false;
    for (const auto name : {L"SDL3.dll", L"avcodec-61.dll", L"avutil-59.dll"})
        if (!std::filesystem::is_regular_file(backend.parent_path() / name, error)) return false;
    return true;
}
std::optional<std::filesystem::path> pick_iso_dialog(const std::filesystem::path &initial_dir) {
    std::vector<wchar_t> file_buffer(32768, L'\0');
    std::wstring initial;
    std::error_code error;
    if (!initial_dir.empty() && std::filesystem::is_directory(initial_dir, error) && !error) {
        initial = initial_dir.wstring();
    }
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFilter = L"PSP Disc Images (*.iso)\0*.iso\0All Files (*.*)\0*.*\0";
    dialog.lpstrFile = file_buffer.data();
    dialog.nMaxFile = DWORD(file_buffer.size());
    dialog.lpstrInitialDir = initial.empty() ? nullptr : initial.c_str();
    dialog.lpstrTitle = L"Select The Sims 2 PSP ISO (USA ULUS-10031 or Europe ULES-00211)";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!GetOpenFileNameW(&dialog)) return std::nullopt;
    return std::filesystem::path(file_buffer.data());
}
std::optional<std::filesystem::path> prompt_for_valid_iso(
    const std::filesystem::path &folder,
    const std::filesystem::path &config_path,
    bool &europe) {
    std::filesystem::path initial_dir;
    if (const auto saved = sims2::display::load_saved_iso(config_path)) {
        std::error_code error;
        if (std::filesystem::is_directory(saved->parent_path(), error) && !error) {
            initial_dir = saved->parent_path();
        }
    }
    if (initial_dir.empty() && sims2::display::has_local_iso_files(folder)) {
        initial_dir = folder;
    }
    for (;;) {
        const auto picked = pick_iso_dialog(initial_dir);
        if (!picked) return std::nullopt;
        initial_dir = picked->parent_path();
        try {
            europe = sims2::display::european_disc(*picked);
            std::string ignored;
            (void)sims2::display::save_iso_path(config_path, *picked, ignored);
            return *picked;
        } catch (const std::exception &error) {
            const std::wstring message = widen_utf8(error.what()) +
                L"\n\nSelect a different ISO? (USA ULUS-10031 or Europe ULES-00211)";
            if (MessageBoxW(nullptr, message.c_str(), L"The Sims 2 PSP",
                            MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) {
                return std::nullopt;
            }
        }
    }
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    wchar_t module[32768]{};
    if (!GetModuleFileNameW(nullptr, module, 32768)) return fail(L"Cannot locate the game folder.");
    const auto folder = std::filesystem::path(module).parent_path();
    int argc = 0;
    ArgvGuard argv{CommandLineToArgvW(GetCommandLineW(), &argc)};
    if (!argv.ptr) return fail(L"Cannot read the launch arguments.");
    using sims2::display::GraphicsBackend;
#if defined(SIMS2_PRIMARY_VULKAN)
    constexpr auto primary = GraphicsBackend::Vulkan;
#else
    constexpr auto primary = GraphicsBackend::D3D11;
#endif
#if defined(SIMS2_RUNTIME_SUBDIR)
    const auto runtime_base = folder / SIMS2_RUNTIME_SUBDIR;
#else
    const auto runtime_base = folder;
#endif
    const auto default_boot = runtime_base / L"game" / L"PSP_GAME" / L"SYSDIR" / L"BOOT.BIN";
    const auto resolve_backend = [&](bool europe, GraphicsBackend &selected) -> std::filesystem::path {
        auto settings_path = sims2::display::host_settings_path();
        if (europe && !std::getenv("SIMS2_SETTINGS_PATH")) settings_path.replace_filename("settings-europe.ini");
        const auto settings = sims2::display::load_host_settings(settings_path);
        selected = settings.graphics_backend;
        // Explicit shortcuts can recover a saved choice without opening the game.
        if (const auto *choice = std::getenv("SIMS2_GRAPHICS_BACKEND")) {
            const std::string value(choice);
            if (value == "vulkan") selected = GraphicsBackend::Vulkan;
            else if (value == "d3d11") selected = GraphicsBackend::D3D11;
            else if (value == "auto") selected = GraphicsBackend::Default;
            else throw std::runtime_error("Unknown graphics backend; use auto, d3d11 or vulkan.");
        }
        auto runtime_folder = runtime_base;
#if !defined(SIMS2_EUROPE) && !defined(SIMS2_RUNTIME_SUBDIR)
        if (europe) runtime_folder /= "europe";
#endif
        return sims2::display::selected_runtime(runtime_folder, selected, primary);
    };

    if (argc == 2 && std::wstring_view(argv.ptr[1]) == L"--check") {
        try {
            GraphicsBackend selected{};
            return runtime_files_present(resolve_backend(false, selected)) ? 0 : 1;
        } catch (const std::exception &) { return 1; }
    }
    if (argc == 3 && std::wstring_view(argv.ptr[1]) == L"--check-disc") {
        bool europe = false;
        try { europe = sims2::display::european_disc(argv.ptr[2]); }
        catch (const std::exception &) { return 2; }
        try {
            GraphicsBackend selected{};
            return runtime_files_present(resolve_backend(europe, selected)) ? 0 : 1;
        } catch (const std::exception &) { return 1; }
    }
    if (argc == 2) {
        const std::wstring_view arg1(argv.ptr[1]);
        if (arg1 == L"--help" || arg1 == L"-h" || arg1 == L"/?") {
            MessageBoxW(nullptr,
                L"The Sims 2 PSP - Standalone Launcher\n\n"
                L"- Double-click sims2.exe to play (select your USA ULUS-10031 or Europe ULES-00211 ISO on first launch, or place a single ISO next to sims2.exe).\n"
                L"- Drag and drop an ISO onto sims2.exe, or run: sims2.exe \"path\\to\\game.iso\"\n"
                L"- Hold Shift while opening sims2.exe, or run sims2.exe --select-iso, to choose a different ISO.\n"
                L"- Press F1 (or L3+R3 on controller) in-game for display, audio, and keyboard/controller key mapping.",
                L"The Sims 2 PSP", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
    }

    bool europe = false;
    std::filesystem::path boot_path = default_boot;
    std::filesystem::path iso_path;
    const auto iso_config = sims2::display::standalone_iso_config_path();

    if (argc == 3 && std::wstring_view(argv.ptr[1]) != L"--iso") {
        // Explicit 2-argument form (RecompLauncher and scripts): do not touch saved standalone ISO.
        boot_path = argv.ptr[1];
        iso_path = argv.ptr[2];
        try { europe = sims2::display::european_disc(iso_path); }
        catch (const std::exception &error) { return fail(widen_utf8(error.what())); }
    } else if ((argc == 3 && std::wstring_view(argv.ptr[1]) == L"--iso") ||
               (argc == 2 && std::wstring_view(argv.ptr[1]) != L"--select-iso")) {
        const std::wstring_view candidate(argc == 3 ? argv.ptr[2] : argv.ptr[1]);
        if (argc == 2 && candidate.starts_with(L"--")) {
            return fail(L"Unknown option: " + std::wstring(candidate) +
                        L"\n\nRun sims2.exe --help for standalone launch options.");
        }
        iso_path = std::filesystem::path(candidate);
        try { europe = sims2::display::european_disc(iso_path); }
        catch (const std::exception &error) { return fail(widen_utf8(error.what())); }
        std::string ignored;
        (void)sims2::display::save_iso_path(iso_config, iso_path, ignored);
    } else if (argc == 1 || (argc == 2 && std::wstring_view(argv.ptr[1]) == L"--select-iso")) {
        const bool explicit_select = argc == 2;
        const wchar_t *env_iso = explicit_select ? nullptr : _wgetenv(L"SIMS2_ISO");
        if (env_iso && *env_iso != L'\0') {
            iso_path = std::filesystem::path(env_iso);
            try { europe = sims2::display::european_disc(iso_path); }
            catch (const std::exception &error) { return fail(widen_utf8(error.what())); }
        } else {
            const bool shift_held = !explicit_select && ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
            if (!explicit_select && !shift_held) {
                if (const auto resolved = sims2::display::resolve_standalone_iso(folder, iso_config)) {
                    iso_path = resolved->path;
                    europe = resolved->europe;
                }
            }
            if (iso_path.empty()) {
                const auto picked = prompt_for_valid_iso(folder, iso_config, europe);
                if (!picked) return 0;
                iso_path = *picked;
            }
        }
    } else {
        return fail(L"Invalid arguments.\n\nDouble-click sims2.exe to play, drag an ISO onto sims2.exe, or run sims2.exe --help.");
    }

#if defined(SIMS2_EUROPE)
    if (!europe) {
        return fail(L"This build only includes the European (ULES-00211) runtime, but a USA (ULUS-10031) ISO was selected.");
    }
#endif

    GraphicsBackend selected{};
    std::filesystem::path backend;
    try { backend = resolve_backend(europe, selected); }
    catch (const std::exception &error) { return fail(widen_utf8(error.what())); }

    auto region_runtime_folder = runtime_base;
#if !defined(SIMS2_EUROPE) && !defined(SIMS2_RUNTIME_SUBDIR)
    if (europe) region_runtime_folder /= "europe";
#endif

    // Clean portable-host releases ship zero precompiled game code. On first
    // standalone launch, region switch, or update from an older build, build
    // the local runtime from the user's ISO automatically before starting.
    if (sims2::display::clean_host_needs_setup(folder, region_runtime_folder, backend)) {
        const auto setup_exe = folder / L"sims2_setup.exe";
        std::error_code setup_error;
        if (!std::filesystem::is_regular_file(setup_exe, setup_error) || setup_error) {
            return fail(L"First-time local setup requires sims2_setup.exe beside sims2.exe.\n\nRe-extract the full release archive.");
        }
        std::wstring setup_cmd = quote(setup_exe.wstring()) + L" " + quote(iso_path.wstring())
            + L" --install-dir " + quote(folder.wstring());
        STARTUPINFOW setup_startup{}; setup_startup.cb = sizeof(setup_startup);
        PROCESS_INFORMATION setup_proc{};
        HANDLE setup_job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION setup_limits{};
        setup_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!setup_job || !SetInformationJobObject(setup_job, JobObjectExtendedLimitInformation, &setup_limits, sizeof(setup_limits))) {
            if (setup_job) CloseHandle(setup_job);
            return fail(L"Cannot create the setup process group.");
        }
        const auto setup_started = CreateProcessW(setup_exe.c_str(), setup_cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NEW_CONSOLE | CREATE_SUSPENDED, nullptr, folder.c_str(), &setup_startup, &setup_proc);
        if (!setup_started) {
            CloseHandle(setup_job);
            return fail(L"Cannot start sims2_setup.exe to build the local game runtime.");
        }
        if (!AssignProcessToJobObject(setup_job, setup_proc.hProcess)) {
            TerminateProcess(setup_proc.hProcess, 1);
            CloseHandle(setup_proc.hThread); CloseHandle(setup_proc.hProcess); CloseHandle(setup_job);
            return fail(L"Cannot attach sims2_setup.exe to its process group.");
        }
        ResumeThread(setup_proc.hThread);
        CloseHandle(setup_proc.hThread);
        WaitForSingleObject(setup_proc.hProcess, INFINITE);
        DWORD setup_code = 1;
        GetExitCodeProcess(setup_proc.hProcess, &setup_code);
        CloseHandle(setup_proc.hProcess);
        CloseHandle(setup_job);
        if (setup_code != 0) {
            wchar_t local_buf[32768]{};
            std::wstring log_hint = L"%LOCALAPPDATA%\\Sims2PSPRecomp\\logs\\setup.log";
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_buf, 32768)) {
                log_hint = (std::filesystem::path(local_buf) / L"Sims2PSPRecomp" / L"logs" / L"setup.log").wstring();
            }
            return fail(L"First-time local setup did not complete.\n\nDetails are saved in:\n" + log_hint);
        }
    }

    std::error_code backend_error;
    const auto prepared = std::filesystem::is_regular_file(backend, backend_error);
    if (!prepared) {
#if defined(SIMS2_RUNTIME_SUBDIR)
        return fail(L"The game runtime has not been built yet.\n\nRun build.py or RecompLauncher setup first, or download a prebuilt release.");
#else
        return fail(L"The selected graphics runtime is not installed.\n\nInstall a release containing both renderers for your disc region, or select an installed renderer.");
#endif
    }
    std::wstring command = quote(backend.wstring()) + L" " + quote(boot_path.wstring()) + L" " + quote(iso_path.wstring())
        + L" --max-dispatches unlimited";
    // Desktop play always uses a live window and keyboard, with no automated
    // input, screenshot pauses, headless slot selection or diagnostic budget.
    SetEnvironmentVariableW(L"SIMS2_WINDOW", L"1");
    for (const auto name : {L"SIMS2_STOP_AFTER_FRAMES", L"SIMS2_INPUT_SCRIPT", L"SIMS2_LIVE_INPUT",
            L"SIMS2_STATE_JSON", L"SIMS2_CAPTURE_BMP", L"SIMS2_CAPTURE_LAST_BMP", L"SIMS2_SAVE_SLOT",
            L"SIMS2_PACE", L"SIMS2_AUDIO", L"SIMS2_AUDIO_SILENT", L"SIMS2_FRAME_CSV",
            L"SIMS2_TRACE_UI", L"SIMS2_TRACE_UI_US", L"SIMS2_TIMING_TRACE", L"SIMS2_EXPERIMENTAL_RENDER_HZ", L"PSPRECOMP_HLE_REGISTRY", L"SIMS2_TEST_FAIL_SUBMIT", L"SIMS2_TEST_PRESENT_DELAY_MS", L"SIMS2_TEST_AUDIO_MARGIN_MS", L"SIMS2_TEST_SUBMIT_DRAWS", L"SIMS2_TEST_BATCH", L"SIMS2_TEST_SYNC_READBACK"})
        SetEnvironmentVariableW(name, nullptr);
    wchar_t local[32768]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768)) return fail(L"Cannot locate the local application data folder.");
    const auto logs = std::filesystem::path(local) / L"Sims2PSPRecomp" / L"logs";
    std::error_code error;
    std::filesystem::create_directories(logs, error);
    if (error) return fail(L"Cannot create the game log folder.");
    const auto log_path = logs / L"latest.log";
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE log = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE || input == INVALID_HANDLE_VALUE) {
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
        return fail(L"Cannot open the game log.");
    }
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = startup.hStdError = log; startup.hStdInput = input;
    PROCESS_INFORMATION process{};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        if (job) CloseHandle(job);
        CloseHandle(input); CloseHandle(log);
        return fail(L"Cannot create the game process group.");
    }
    const auto started = CreateProcessW(backend.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, backend.parent_path().c_str(), &startup, &process);
    CloseHandle(input); CloseHandle(log);
    if (!started) {
        CloseHandle(job);
        return fail(L"Cannot start the game runtime. Re-extract the release archive or verify your installation.");
    }
    if (!AssignProcessToJobObject(job, process.hProcess)) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread); CloseHandle(process.hProcess); CloseHandle(job);
        return fail(L"Cannot attach the game runtime to its process group.");
    }
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(process.hProcess, &code); CloseHandle(process.hProcess);
    CloseHandle(job);
    {
        std::ofstream report(log_path, std::ios::app);
        const auto active = selected == GraphicsBackend::Default ? primary : selected;
        report << "[launcher] renderer=" << (active == GraphicsBackend::Vulkan ? "Vulkan" : "D3D11")
            << " region=" << (europe ? "EUROPE" : "USA") << " exit_code=0x" << std::hex << code << '\n';
    }
    std::ifstream output(log_path);
    const std::string contents((std::istreambuf_iterator<char>(output)), {});
    if (code == 0 || (code == 3 && contents.find("Stopped: Window closed") != std::string::npos)) return 0;
    return fail(L"The game stopped unexpectedly.\n\nDetails are saved in:\n" + log_path.wstring());
}
