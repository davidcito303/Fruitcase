// SPDX-License-Identifier: AGPL-3.0-or-later
#include "FlInstall.h"

#include <algorithm>
#include <system_error>
#include <cctype>
#include <cstdint>

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <windows.h>
  #include <shlobj.h>
#endif

namespace fs = std::filesystem;

namespace fruitcase::flhost
{
namespace
{
std::string lower (std::string s)
{
    std::transform (s.begin(), s.end(), s.begin(), [] (unsigned char c) { return (char) std::tolower (c); });
    return s;
}

// Plugins hidden from the picker, with the reason (see docs/SDK.md "Plugin status"). Edit this list.
// restorable = true: a saved project that already uses the plugin still loads it.
struct HiddenPlugin { const char* id; bool restorable; const char* reason; };

const char* const kMobile =
    "needs FL Studio's .NET bridge (FLMManaged) and FL-only data paths; it can't start outside FL Studio";

const char* const kWasp = "has no 64-bit version; the plugin in FL Studio's folder is only a placeholder that says so";

const HiddenPlugin kHiddenPlugins[] = {
    { "Wasp",                     true,  kWasp },
    { "Wasp XT",                  true,  kWasp },
    { "FL Studio Mobile",         false, kMobile },
    { "FL Studio Mobile Rack",    false, kMobile },
    { "FL Studio Mobile Rack FX", false, kMobile },
};

void applyHiddenList (FlPluginEntry& e)
{
    for (const auto& h : kHiddenPlugins)
        if (lower (e.id) == lower (h.id))
        {
            e.unsupportedReason = h.reason;
            e.restorable = h.restorable;
            return;
        }
}

#if defined(_WIN32)
std::optional<fs::path> registryInstallPath()
{
    for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER })
    {
        wchar_t buf[MAX_PATH * 2] {};
        DWORD size = sizeof (buf);
        if (RegGetValueW (root, L"SOFTWARE\\Image-Line\\Shared\\Paths", L"Install path",
                          RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS && buf[0] != 0)
        {
            fs::path p (buf);
            if (fs::exists (p / "Plugins" / "Fruity")) return p;
        }
    }
    return std::nullopt;
}
#endif

bool isPluginBinary (const fs::path& p, const std::string& folderName)
{
    const auto ext = lower (p.extension().string());
#if defined(_WIN32)
    if (ext != ".dll") return false;
#else
    if (ext != ".dylib" && ext != ".bundle") return false;
#endif
    const auto stem = lower (p.stem().string());
    const auto want = lower (folderName);
    // Exact match or standard suffixes (official installs).
    if (stem == want || stem == want + "_x64" || stem == want + "_arm64") return true;
    // Relaxed: accept any DLL whose name starts with the folder name (source builds may
    // produce names like "Sytrus_debug", "Harmor_dev", "FPC_x64_d").
    if (stem.rfind (want, 0) == 0) return true;
    return false;
}
} // namespace

std::optional<fs::path> findFlInstall()
{
#if defined(_WIN32)
    // Manual override: set FRUITCASE_FL_PATH to the FL folder for non-standard installs
    // (source builds, portable installs, custom locations). The folder only needs to contain
    // the Plugins/Fruity tree; FL64.exe and the registry entry are not required.
    char envBuf[MAX_PATH * 2] {};
    if (GetEnvironmentVariableA ("FRUITCASE_FL_PATH", envBuf, sizeof envBuf) > 0)
    {
        fs::path p (envBuf);
        std::error_code ec;
        if (fs::is_directory (p, ec)) return p;
    }

    if (auto p = registryInstallPath()) return p;

    // Fallback: newest "FL Studio*" folder under Program Files\Image-Line.
    std::vector<fs::path> candidates;
    for (const char* base : { "C:\\Program Files\\Image-Line", "C:\\Program Files (x86)\\Image-Line" })
    {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator (base, ec))
            if (e.is_directory() && e.path().filename().string().rfind ("FL Studio", 0) == 0
                && fs::exists (e.path() / "Plugins" / "Fruity"))
                candidates.push_back (e.path());
    }
    if (! candidates.empty())
        return *std::max_element (candidates.begin(), candidates.end());

    // Last resort: scan common developer/build locations.
    for (const char* base : { "C:\\Program Files\\Image-Line", "C:\\Program Files (x86)\\Image-Line" })
    {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator (base, ec))
            if (e.is_directory() && fs::exists (e.path() / "Plugins", ec))
                candidates.push_back (e.path());
    }
    if (! candidates.empty())
        return *std::max_element (candidates.begin(), candidates.end());
#endif
    return std::nullopt; // macOS: deferred (see ROADMAP)
}

std::vector<FlPluginEntry> scanPlugins (const fs::path& flInstall)
{
    std::vector<FlPluginEntry> out;
    for (const auto& [sub, isGen] : { std::pair { "Generators", true }, std::pair { "Effects", false } })
    {
        const auto dir = flInstall / "Plugins" / "Fruity" / sub;
        std::error_code ec;
        if (! fs::is_directory (dir, ec)) continue; // skip quietly if the category folder doesn't exist
        for (const auto& folder : fs::directory_iterator (dir, ec))
        {
            if (! folder.is_directory()) continue;
            const auto name = folder.path().filename().string();
            std::error_code ec2;
            for (const auto& f : fs::directory_iterator (folder.path(), ec2))
            {
                if (! f.is_regular_file() || ! isPluginBinary (f.path(), name)) continue;
                FlPluginEntry e;
                e.id = name;
                e.dll = f.path();
                e.relPath = fs::relative (f.path(), flInstall).generic_string();
                e.generator = isGen;
                applyHiddenList (e);
                out.push_back (std::move (e));
                break;
            }
        }
    }

    // Relaxed scan: if the standard structure found nothing, try a flat Plugins directory
    // (source builds may place DLLs directly under Plugins/).
    if (out.empty())
    {
        const auto pluginsDir = flInstall / "Plugins";
        std::error_code ec;
        if (fs::is_directory (pluginsDir, ec))
        {
            for (auto it = fs::recursive_directory_iterator (pluginsDir, fs::directory_options::skip_permission_denied, ec);
                 it != fs::recursive_directory_iterator(); it.increment (ec))
            {
                if (ec) break;
                if (! it->is_regular_file()) continue;
                const auto ext = lower (it->path().extension().string());
                if (ext != ".dll") continue;
                FlPluginEntry e;
                e.id = it->path().stem().string();
                for (const char* suffix : { "_x64", "_arm64", "_debug", "_d" })
                {
                    const std::string sfx (suffix);
                    if (e.id.size() > sfx.size() && lower (e.id.substr (e.id.size() - sfx.size())) == sfx)
                    {
                        e.id.resize (e.id.size() - sfx.size());
                        break;
                    }
                }
                e.dll = it->path();
                e.relPath = fs::relative (it->path(), flInstall).generic_string();
                e.generator = true; // assume generator when structure is unknown
                applyHiddenList (e);
                out.push_back (std::move (e));
            }
        }
    }

    std::sort (out.begin(), out.end(), [] (auto& a, auto& b) { return lower (a.id) < lower (b.id); });
    return out;
}

namespace
{
std::optional<fs::path> userPresetRoot()
{
#if defined(_WIN32)
    PWSTR docs = nullptr;
    std::optional<fs::path> out;
    if (SHGetKnownFolderPath (FOLDERID_Documents, 0, nullptr, &docs) == S_OK)
        out = fs::path (docs) / "Image-Line" / "FL Studio" / "Presets" / "Plugin presets";
    CoTaskMemFree (docs);
    return out;
#else
    return std::nullopt;
#endif
}

// The plugin's own preset format, for plugins whose presets come in it; "" for the others.
std::string nativePresetExtension (const std::string& pluginId)
{
    const auto id = lower (pluginId);
    if (id == "gms") return ".gmsynth";
    if (id == "minisynth") return ".flms";
    if (id == "morphine") return ".mrp";
    if (id == "toxic biohazard") return ".tbio";
    return {};
}

void collectPresets (const fs::path& dir, const std::string& nativeExt, bool user, std::vector<PresetEntry>& out)
{
    std::error_code ec;
    if (! fs::is_directory (dir, ec)) return;
    for (auto it = fs::recursive_directory_iterator (dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment (ec))
    {
        if (ec) break;
        if (! it->is_regular_file()) continue;
        try
        {
            const auto ext = lower (it->path().extension().string());
            const bool native = ! nativeExt.empty() && ext == nativeExt;
            if (! native && ext != ".fst") continue;
            PresetEntry p;
            p.native = native;
            p.name = it->path().stem().string();
            p.category = fs::relative (it->path().parent_path(), dir).generic_string();
            if (p.category == ".") p.category.clear();
            p.file = it->path();
            p.user = user;
            out.push_back (std::move (p));
        }
        catch (const std::system_error&) {} // a name the plugins' ANSI strings can't hold: left out
    }
}
} // namespace

std::vector<PresetEntry> listPresets (const fs::path& flInstall, const FlPluginEntry& plugin)
{
    std::vector<PresetEntry> out;
    const auto nativeExt = nativePresetExtension (plugin.id);
    const char* kind = plugin.generator ? "Generators" : "Effects";
    collectPresets (flInstall / "Data" / "Patches" / "Plugin presets" / kind / plugin.id, nativeExt, false, out);
    if (auto u = userPresetRoot()) collectPresets (*u / kind / plugin.id, nativeExt, true, out);
    std::sort (out.begin(), out.end(), [] (const PresetEntry& a, const PresetEntry& b) {
        if (a.user != b.user) return ! a.user; // factory first
        const auto ca = lower (a.category), cb = lower (b.category);
        return ca != cb ? ca < cb : lower (a.name) < lower (b.name);
    });
    return out;
}

std::optional<fs::path> userPresetDir (const FlPluginEntry& plugin)
{
    if (auto u = userPresetRoot()) return *u / (plugin.generator ? "Generators" : "Effects") / plugin.id;
    return std::nullopt;
}

std::vector<fs::path> createFolders (const fs::path& dir)
{
    std::vector<fs::path> missing;
    std::error_code ec;
    for (auto p = dir; ! p.empty() && ! fs::exists (p, ec); p = p.parent_path())
    {
        missing.insert (missing.begin(), p);
        if (p == p.parent_path()) break;
    }
    std::vector<fs::path> created;
    for (const auto& p : missing)
    {
        if (! fs::create_directory (p, ec)) break;
        created.push_back (p);
    }
    return created;
}

void removeFoldersIfEmpty (const std::vector<fs::path>& created)
{
    std::error_code ec;
    for (auto it = created.rbegin(); it != created.rend(); ++it)
    {
        if (! fs::is_directory (*it, ec) || ! fs::is_empty (*it, ec) || ec) return;
        fs::remove (*it, ec);
    }
}

std::string displayParamName (const std::string& raw)
{
    size_t i = 0;
    while (i + 1 < raw.size() && raw[i] == '^')
    {
        const char c = raw[i + 1];
        if (c == '^')
        {
            const auto end = raw.find ('^', i + 2); // hotkey hint "^^key^"
            if (end == std::string::npos) break;
            i = end + 1;
        }
        else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) i += 2; // flag "^b"
        else break;
    }
    std::string s;
    for (; i < raw.size(); ++i)
        if ((unsigned char) raw[i] >= 0x20 && raw[i] != 0x7f) s += raw[i];
    const auto first = s.find_first_not_of (' ');
    if (first == std::string::npos) return {};
    return s.substr (first, s.find_last_not_of (' ') - first + 1);
}

std::string presetPluginName (const FlPluginEntry& plugin, const std::string& longName)
{
    if (! longName.empty() && lower (longName) == lower (plugin.id)) return longName;
    auto stem = plugin.dll.stem().string();
    for (const char* suffix : { "_x64", "_x86", "_arm64" })
    {
        const std::string sfx (suffix);
        if (stem.size() > sfx.size() && lower (stem.substr (stem.size() - sfx.size())) == sfx)
        {
            stem.resize (stem.size() - sfx.size());
            break;
        }
    }
    return lower (stem) == lower (plugin.id) ? stem : plugin.id;
}

std::string flVersionString (const fs::path& flInstall)
{
#if defined(_WIN32)
    const auto exe = flInstall / "FL64.exe";
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW (exe.c_str(), &dummy);
    if (size == 0) return "21.1.0.0"; // default for source builds without FL64.exe
    std::vector<std::uint8_t> buf (size);
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (! GetFileVersionInfoW (exe.c_str(), 0, size, buf.data())
        || ! VerQueryValueW (buf.data(), L"\\", (void**) &ffi, &len) || ffi == nullptr)
        return "21.1.0.0";
    return std::to_string (HIWORD (ffi->dwFileVersionMS)) + "." + std::to_string (LOWORD (ffi->dwFileVersionMS)) + "."
         + std::to_string (HIWORD (ffi->dwFileVersionLS)) + "." + std::to_string (LOWORD (ffi->dwFileVersionLS));
#else
    (void) flInstall;
    return {};
#endif
}

std::optional<fs::path> newInstancePreset (const fs::path& flInstall, const FlPluginEntry& plugin)
{
    const auto id = lower (plugin.id);
    fs::path file;
    if (id == "flex")
        file = flInstall / "Data" / "System" / "FLEX.fst";
    else if (id == "fl keys" || id == "fpc" || id == "fruity drumsynth live") // empty and silent without one
        file = flInstall / "Data" / "Patches" / "Plugin presets" / "Generators" / plugin.id / "Default.fst";
    else
        return std::nullopt;
    std::error_code ec;
    if (! fs::is_regular_file (file, ec)) return std::nullopt;
    return file;
}

std::optional<FlPluginEntry> resolvePlugin (const std::vector<FlPluginEntry>& installed,
                                            const std::string& id, const std::string& relPath)
{
    const auto lid = lower (id);
    for (const auto& e : installed)
        if (lower (e.id) == lid) return e;

    const auto lrel = lower (relPath);
    for (const auto& e : installed)
        if (! lrel.empty() && lower (e.relPath) == lrel) return e;

    return std::nullopt;
}

} // namespace fruitcase::flhost
