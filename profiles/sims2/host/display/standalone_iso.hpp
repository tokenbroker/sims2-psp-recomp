#pragma once
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include "display/disc_region.hpp"
#include "display/host_settings.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace sims2::display {

struct ResolvedStandaloneIso {
    std::filesystem::path path;
    bool europe = false;
};

inline std::filesystem::path standalone_iso_config_path() {
    if (const auto *override_path = std::getenv("SIMS2_ISO_CONFIG");
        override_path && *override_path != '\0') {
        return std::filesystem::path(override_path);
    }
    return host_settings_path().parent_path() / "standalone-iso.txt";
}

inline bool has_iso_extension(const std::filesystem::path &path) {
    auto ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".iso";
}

inline std::optional<std::filesystem::path> load_saved_iso(const std::filesystem::path &config_path) {
    std::ifstream input(config_path, std::ios::binary);
    if (!input) return std::nullopt;
    std::string line;
    if (!std::getline(input, line)) return std::nullopt;
    if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
        static_cast<unsigned char>(line[1]) == 0xBB &&
        static_cast<unsigned char>(line[2]) == 0xBF) {
        line.erase(0, 3);
    }
    const auto is_space = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!line.empty() && is_space(static_cast<unsigned char>(line.front()))) line.erase(line.begin());
    while (!line.empty() && is_space(static_cast<unsigned char>(line.back()))) line.pop_back();
    if (line.size() >= 2 && line.front() == '"' && line.back() == '"') {
        line = line.substr(1, line.size() - 2);
    }
    if (line.empty()) return std::nullopt;
    std::u8string u8(line.size(), u8'\0');
    for (std::size_t i = 0; i < line.size(); ++i) u8[i] = static_cast<char8_t>(line[i]);
    return std::filesystem::path(u8);
}

inline bool save_iso_path(const std::filesystem::path &config_path,
                          const std::filesystem::path &iso_path,
                          std::string &error) {
    auto temporary = config_path;
#if defined(_WIN32)
    temporary += "." + std::to_string(GetCurrentProcessId()) + ".tmp";
#else
    temporary += ".tmp";
#endif
    try {
        if (!config_path.parent_path().empty()) {
            std::filesystem::create_directories(config_path.parent_path());
        }
        const auto u8 = iso_path.u8string();
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char *>(u8.data()), static_cast<std::streamsize>(u8.size()));
        output.put('\n');
        output.close();
        if (!output) throw std::runtime_error("Cannot write standalone ISO configuration");
#if defined(_WIN32)
        if (!MoveFileExW(temporary.c_str(), config_path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::system_error(GetLastError(), std::system_category(),
                                    "Cannot replace standalone ISO configuration");
        }
#else
        std::filesystem::rename(temporary, config_path);
#endif
        error.clear();
        return true;
    } catch (const std::exception &failure) {
        error = failure.what();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
}

inline bool has_local_iso_files(const std::filesystem::path &folder) {
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(folder, error)) {
        if (error) break;
        std::error_code status_error;
        if (entry.is_regular_file(status_error) && !status_error && has_iso_extension(entry.path())) {
            return true;
        }
    }
    return false;
}

inline std::optional<ResolvedStandaloneIso> find_single_local_iso(const std::filesystem::path &folder) {
    std::optional<ResolvedStandaloneIso> match;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(folder, error)) {
        if (error) break;
        std::error_code status_error;
        if (!entry.is_regular_file(status_error) || status_error || !has_iso_extension(entry.path())) {
            continue;
        }
        try {
            const bool europe = european_disc(entry.path());
            if (match) return std::nullopt; // Multiple supported ISOs; let the user choose.
            match = ResolvedStandaloneIso{entry.path(), europe};
        } catch (const std::exception &) {
            // Ignore unrelated or incomplete ISO files in the folder.
        }
    }
    return match;
}

inline std::optional<ResolvedStandaloneIso> resolve_standalone_iso(
    const std::filesystem::path &folder,
    const std::filesystem::path &config_path) {
    if (const auto saved = load_saved_iso(config_path)) {
        std::error_code error;
        if (std::filesystem::is_regular_file(*saved, error) && !error) {
            try {
                const bool europe = european_disc(*saved);
                return ResolvedStandaloneIso{*saved, europe};
            } catch (const std::exception &) {
                // Saved ISO is no longer supported or readable; fall back to local discovery or prompt.
            }
        }
    }
    return find_single_local_iso(folder);
}

inline std::optional<std::string> read_json_string_field(const std::filesystem::path &path,
                                                         std::string_view key) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return std::nullopt;
    const std::string text((std::istreambuf_iterator<char>(input)), {});
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = text.find(needle);
    if (pos == std::string::npos) return std::nullopt;
    pos += needle.size();
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) ++pos;
    if (pos >= text.size() || text[pos] != ':') return std::nullopt;
    ++pos;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) ++pos;
    if (pos >= text.size() || text[pos] != '"') return std::nullopt;
    ++pos;
    std::string value;
    while (pos < text.size() && text[pos] != '"') {
        if (text[pos] == '\\' && pos + 1 < text.size()) ++pos;
        value.push_back(text[pos++]);
    }
    if (pos >= text.size()) return std::nullopt;
    return value;
}

inline bool clean_host_needs_setup(const std::filesystem::path &install_folder,
                                   const std::filesystem::path &runtime_folder,
                                   const std::filesystem::path &backend) {
    const auto manifest = install_folder / "host" / "host-manifest.json";
    std::error_code error;
    if (!std::filesystem::is_regular_file(manifest, error) || error) return false;
    const auto expected = read_json_string_field(manifest, "host_fingerprint");
    if (!expected || expected->empty()) return false;
    const auto actual = read_json_string_field(runtime_folder / "runtime-build.json", "host_fingerprint");
    if (!actual || *actual != *expected) return true;
    if (!std::filesystem::is_regular_file(backend, error) || error) return true;
    for (const auto *dll : {"SDL3.dll", "avcodec-61.dll", "avutil-59.dll"}) {
        if (!std::filesystem::is_regular_file(backend.parent_path() / dll, error) || error) return true;
    }
    return false;
}

} // namespace sims2::display
