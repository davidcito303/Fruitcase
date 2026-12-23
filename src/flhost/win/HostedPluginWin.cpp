// Windows implementation of the host side of Image-Line's FL plugin interface.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Rules (docs/ARCHITECTURE.md requirement 3): never answer licence/registration queries with
// anything but "unknown"/0, and never hide messages the plugin shows to the user.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <objidl.h>

#include <fp_plugclass.h>

#include "../HostedPlugin.h"
#include "../PluginPianoNotes.h"
#include "../TransistorBass.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>

namespace fs = std::filesystem;

// Runs a plugin call under the SEH guard; evaluates to false if the plugin crashed (now or before).
#define FC_GUARD(what, ...) guard (what, [&] { __VA_ARGS__; })

namespace fruitcase::flhost
{
namespace
{
constexpr int kPPQ = 96;
// Full scale of a REC_FromMIDI value. The SDK header says 65536 (FromMIDI_Max), but plugins hosted by
// FL 20 and newer expect 2^30 (as Dplug notes too); 65536 lands every value at the bottom of its range.
constexpr int kFromMidiMax = 1 << 30;
constexpr int kFromMidiMaxOld = 1 << 16; // see detectParamScale
constexpr int kMaxVoices = 256;
constexpr int kPluginLoaded = 40; // FPD_PluginLoaded, missing from the crate's header
constexpr int kWaveTables = 6;

template <typename T> intptr_t bitsOf (T v)
{
    static_assert (sizeof (T) == 4);
    std::int32_t i;
    std::memcpy (&i, &v, 4);
    return (intptr_t) i;
}

int fileVersionAsHostVersion (const fs::path& exe)
{
    // FL encodes 1.2.3 as 01002003.
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW (exe.c_str(), &dummy);
    if (size == 0) return 21001000; // default: pretend FL 21.1.0 for source builds without FL64.exe
    std::vector<std::uint8_t> buf (size);
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (! GetFileVersionInfoW (exe.c_str(), 0, size, buf.data())
        || ! VerQueryValueW (buf.data(), L"\\", (void**) &ffi, &len) || ffi == nullptr)
        return 21001000;
    return (int) (HIWORD (ffi->dwFileVersionMS) * 1000000 + LOWORD (ffi->dwFileVersionMS) * 1000
                  + HIWORD (ffi->dwFileVersionLS));
}

// ---------------------------------------------------------------------------------------------
// In-memory IStream for SaveRestoreState.
class MemoryStream final : public IStream
{
public:
    explicit MemoryStream (std::vector<std::uint8_t> initial = {}) : data (std::move (initial)) {}
    std::vector<std::uint8_t> data;

    HRESULT STDMETHODCALLTYPE QueryInterface (REFIID riid, void** out) override
    {
        if (riid == IID_IUnknown || riid == IID_IStream || riid == IID_ISequentialStream)
        {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; } // stack-owned

    HRESULT STDMETHODCALLTYPE Read (void* pv, ULONG cb, ULONG* read) override
    {
        const auto n = (ULONG) std::min<std::size_t> (cb, data.size() - std::min (pos, data.size()));
        if (n > 0) std::memcpy (pv, data.data() + pos, n);
        pos += n;
        if (read) *read = n;
        return n == cb ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Write (const void* pv, ULONG cb, ULONG* written) override
    {
        if (pos + cb > data.size()) data.resize (pos + cb);
        std::memcpy (data.data() + pos, pv, cb);
        pos += cb;
        if (written) *written = cb;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Seek (LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* newPos) override
    {
        long long base = origin == STREAM_SEEK_SET ? 0 : origin == STREAM_SEEK_CUR ? (long long) pos : (long long) data.size();
        const long long p = base + move.QuadPart;
        if (p < 0) return STG_E_INVALIDFUNCTION;
        pos = (std::size_t) p;
        if (newPos) newPos->QuadPart = pos;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize (ULARGE_INTEGER s) override { data.resize ((std::size_t) s.QuadPart); return S_OK; }
    HRESULT STDMETHODCALLTYPE CopyTo (IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit (DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion (ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion (ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stat (STATSTG* st, DWORD) override
    {
        std::memset (st, 0, sizeof (*st));
        st->type = STGTY_STREAM;
        st->cbSize.QuadPart = data.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone (IStream**) override { return E_NOTIMPL; }

private:
    std::size_t pos = 0;
    ULONG refs = 1;
};

// ---------------------------------------------------------------------------------------------
// Newer FL versions hand plugins private host interfaces (e.g. FHD_GetPathManager = 71) whose
// layout isn't public. Some plugins dereference the result without a null check, so we return a
// "null object": a COM-style object whose every method answers 0 / false ("not found / not
// supported"). This is interoperability only; nothing here touches licensing.
namespace nullobj
{
constexpr int kSlots = 128;
intptr_t qi (void*, const void*, void** out)
{
    if ((uintptr_t) out > 0xFFFF) *out = nullptr; // some callers pass junk here
    return (intptr_t) E_NOINTERFACE;
}
intptr_t one (void*) { return 1; }
intptr_t zero() { return 0; }

struct Object { void* const* vtbl; };

const std::array<void*, kSlots>& vtable()
{
    static const auto t = [] {
        std::array<void*, kSlots> a {};
        a.fill ((void*) &zero);
        a[0] = (void*) &qi;
        a[1] = (void*) &one; // AddRef
        a[2] = (void*) &one; // Release
        return a;
    }();
    return t;
}

Object* instance()
{
    static Object o { vtable().data() };
    return &o;
}
} // namespace nullobj

// IPathManager (FHD_GetPathManager). Private FL interface. Observed in Sytrus (FL 2026): slot 6 is
// called as (this, pathId, callback, 0, 0, char out[1024]) -> BOOL. Semantics of pathId are
// mapped from observation (see docs/SDK.md); every query is logged. All other slots behave like nullobj.
namespace pathmgr
{
std::string basePath;                                // set by the host before handing it out
std::function<void (const std::string&)> logFn;

// Private writable folders for FL plugins under %APPDATA%\Fruitcase\ (created on demand, ANSI), so
// FL's own user data is never written to.
std::string privateFolder (const char* name)
{
    char appData[MAX_PATH] {};
    const DWORD n = GetEnvironmentVariableA ("APPDATA", appData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::string();
    const std::string s = std::string (appData) + "\\Fruitcase\\" + name + "\\";
    std::error_code ec;
    fs::create_directories (fs::path (s), ec);
    return GetFileAttributesA (s.c_str()) != INVALID_FILE_ATTRIBUTES ? s : std::string();
}
std::string settingsPath() { static const std::string p = privateFolder ("FL Settings"); return p; }
std::string userDataPath() { static const std::string p = privateFolder ("FL User Data"); return p; }

// FL's own user data folder (Documents\Image-Line\FL Studio\), read-only use. Empty if missing.
std::string flUserDataPath()
{
    static const std::string path = [] {
        char profile[MAX_PATH] {};
        const DWORD n = GetEnvironmentVariableA ("USERPROFILE", profile, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return std::string();
        const std::string s = std::string (profile) + "\\Documents\\Image-Line\\FL Studio\\";
        return GetFileAttributesA (s.c_str()) != INVALID_FILE_ATTRIBUTES ? s : std::string();
    }();
    return path;
}

std::size_t safeStrLen (const void* p) // SEH-guarded; -1 if unreadable
{
    if (p == nullptr) return 0;
    __try { return strnlen ((const char*) p, 260); } __except (EXCEPTION_EXECUTE_HANDLER) { return (std::size_t) -1; }
}

// FL's factory "Packs" folder (<FL>\Data\Patches\Packs\), read-only use. Empty if missing.
std::string flPacksPath()
{
    const std::string s = basePath + "Data\\Patches\\Packs\\";
    return ! basePath.empty() && GetFileAttributesA (s.c_str()) != INVALID_FILE_ATTRIBUTES ? s : std::string();
}

bool exists (const std::string& p) { return GetFileAttributesA (p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// `flag` is the short form's third argument (-1 for the long form).
intptr_t resolvePath (intptr_t id, const std::string& ex, int flag, char* out)
{
    char hex[24];
    std::snprintf (hex, sizeof hex, "%llx", (unsigned long long) id);
    if (out == nullptr || basePath.empty()) return 0;

    // 0x40f (extra "") = the folder where Image-Line's shared code keeps its settings files. FL uses
    // "<user data>\FL Studio\Settings\"; plugins create it and fail to start ("Unable to create
    // directory []") when it's empty. We hand out a private folder so FL's own settings are never touched.
    // 0x415 = the "Packs" folder. FLEX keeps its sound packs in "<Packs>\FLEX\Packs\". The short form's
    // flag picks a root: 0 = the writable one (FLEX writes recent.ini, favorite.ini and cache.json
    // there), answered with a private folder; 1 = FL's factory packs, <FL>\Data\Patches\Packs\ (read
    // only; FLEX lists the packs in both). With `extra` (e.g. "FLEX\Packs\Core Synths.flex2pack", asked
    // before a pack is opened) the file is looked up in the private folder first, then in FL's.
    // 0x42b = FL's user data folder ("Presets" is asked for); read-only, answered only if it exists.
    // 0x3fd = <FL>\System\Internet\ (FLEX reads "Default news.rss" from it).
    // 0x3f3 = the "Plugin presets" folder (`extra` e.g. "Generators\\Morphine"), listed by the plugins' own preset
    // menus (GMS, Morphine, Sawer, Sakura, Minisynth). Flag 1 = FL's factory presets, 0 = the user's own; 2 (a third
    // place, unknown) has no answer. Without a flag: the user's if there are any, else FL's.
    std::string answer;
    if (id == 0x3f3)
    {
        const std::string factory = basePath + "Data\\Patches\\Plugin presets\\" + ex;
        const std::string user = flUserDataPath().empty() ? std::string() : flUserDataPath() + "Presets\\Plugin presets\\" + ex;
        if ((flag == 0 || flag == -1) && ! user.empty() && exists (user)) answer = user;
        else if ((flag == 1 || flag == -1) && exists (factory)) answer = factory;
    }
    else if (id == 0x40f && ex.empty()) answer = settingsPath();
    else if (id == 0x415 && ex.empty()) answer = flag == 1 ? flPacksPath() : userDataPath();
    else if (id == 0x415)
    {
        if (! userDataPath().empty() && exists (userDataPath() + ex)) answer = userDataPath() + ex;
        else if (! flPacksPath().empty() && exists (flPacksPath() + ex)) answer = flPacksPath() + ex;
    }
    else if (id == 0x42b && ! flUserDataPath().empty() && exists (flUserDataPath() + ex))
        answer = flUserDataPath() + ex;
    else if (id == 0x3fd && exists (basePath + "System\\Internet\\" + ex))
        answer = basePath + "System\\Internet\\" + ex;
    if (id == 0x3f3 || id == 0x40f || id == 0x415 || id == 0x42b || id == 0x3fd)
    {
        if (answer.empty()) { if (logFn) logFn (std::string ("path manager: no answer for id=0x") + hex); return 0; }
        strncpy_s (out, 1024, answer.c_str(), _TRUNCATE);
        return 1;
    }

    // Known: 0x3fc = <FL>\Plugins\Fruity\Generators\ + extra. Others are resolved by looking for
    // `extra` under the FL roots plugins use; unknown ids without a match answer "not found".
    std::vector<std::string> roots;
    const std::string gen = basePath + "Plugins\\Fruity\\Generators\\";
    const std::string fx  = basePath + "Plugins\\Fruity\\Effects\\";
    if (id == 0x3fc) roots = { gen };
    else if (id == 0x3fb) roots = { fx };
    else if (! ex.empty()) roots = { gen, fx, basePath, basePath + "Data\\Patches\\Scores\\", basePath + "Data\\Patches\\" };
    for (const auto& r : roots)
    {
        const std::string s = r + ex;
        if (id == 0x3fc || id == 0x3fb || exists (s))
        {
            strncpy_s (out, 1024, s.c_str(), _TRUNCATE);
            return 1;
        }
    }
    if (logFn) logFn (std::string ("path manager: no answer for id=0x") + hex);
    return 0;
}

intptr_t getPath (void*, intptr_t id, const void* extra, intptr_t a4, intptr_t a5, char* out)
{
    char hex[24];
    std::snprintf (hex, sizeof hex, "%llx", (unsigned long long) id);
    const std::size_t exLen = safeStrLen (extra);
    const std::string ex = exLen == (std::size_t) -1 ? std::string ("<bad>") : std::string ((const char*) extra, exLen);
    if (logFn) logFn (std::string ("path manager: GetPath id=0x") + hex + " extra='" + ex + "' a4=" + std::to_string (a4) + " a5=" + std::to_string (a5));
    return resolvePath (id, ex, -1, out);
}

// Slot 0 is not QueryInterface: Newtone (FL 2026) calls it as (this, pathId, BYTE flag, char out[1024])
// -> BOOL, the short form of slot 6 without `extra`. A real QueryInterface would pass a GUID pointer
// as the second argument, so large values are still answered like nullobj::qi.
intptr_t getPathShort (void* self, intptr_t id, intptr_t flag, char* out)
{
    if ((uintptr_t) id > 0xFFFF) return nullobj::qi (self, (const void*) id, (void**) out);
    char hex[24];
    std::snprintf (hex, sizeof hex, "%llx", (unsigned long long) id);
    if (logFn) logFn (std::string ("path manager: GetPath (short) id=0x") + hex + " flag=" + std::to_string (flag & 0xff));
    return resolvePath (id, "", (int) (flag & 0xff), out);
}

std::string argText (intptr_t v) // a number, or the ANSI string it points to when that's readable
{
    if ((uintptr_t) v < 0x10000) return std::to_string (v);
    const std::size_t n = safeStrLen ((const void*) v);
    if (n == (std::size_t) -1) return std::to_string (v);
    return "'" + std::string ((const char*) v, n) + "'";
}

// Slot 2: FindFiles (this, pathId, const char* subFolder, const char* exts, list, int flags, int, void*) -> BOOL.
// Seen in FL Keys (FL 2026): it lists "<FL Keys>\Wavtables\" for ".WTI" (several extensions are joined
// with '|'), with flags 0x4f, and later opens <subFolder><item>.wti, so items are bare file names
// without extension. `list` is the plugin's TSearchDirStringList, built as a host callback object:
// vtable slot 0 is Add (this, const char* name, void* data). Files are added sorted by name.
intptr_t findFiles (void*, intptr_t id, const char* sub, const char* exts, void* list, intptr_t flags, intptr_t a7, intptr_t a8)
{
    const std::size_t subLen = safeStrLen (sub), extLen = safeStrLen (exts);
    if (subLen == (std::size_t) -1 || extLen == (std::size_t) -1) return 0;
    const std::string s (sub ? sub : "", subLen), e (exts ? exts : "", extLen);
    char hex[24];
    std::snprintf (hex, sizeof hex, "%llx", (unsigned long long) id);
    if (logFn) logFn (std::string ("path manager: FindFiles id=0x") + hex + " sub='" + s + "' exts='" + e + "' flags=0x"
                      + [&] { char b[16]; std::snprintf (b, sizeof b, "%x", (unsigned) flags); return std::string (b); }()
                      + " " + std::to_string ((int) a7) + " " + std::to_string (a8));
    if (list == nullptr || basePath.empty()) return 0;

    char dir[1024] {};
    if (! getPath (nullptr, id, s.c_str(), 0, 0, dir)) return 0;

    std::vector<std::string> wanted; // lower-case extensions, e.g. ".wti"
    for (std::size_t p = 0; p <= e.size();)
    {
        const std::size_t q = std::min (e.find ('|', p), e.size());
        std::string x = e.substr (p, q - p);
        if (! x.empty() && x[0] == '*') x.erase (0, 1);
        for (auto& c : x) c = (char) std::tolower ((unsigned char) c);
        if (! x.empty()) wanted.push_back (x);
        p = q + 1;
    }

    // Flag bits inferred from callers: 0x40 = names only (else full path), 0x04 = strip the extension,
    // 0x08 = include subfolders (ZGameEditor's effects and Dashboard's artwork live in subfolders; every
    // caller seen passes it, and none of their folders have matches deeper down that would be wrong).
    const bool nameOnly = (flags & 0x40) != 0, stripExt = (flags & 0x04) != 0, recursive = (flags & 0x08) != 0;
    std::vector<std::string> names;
    std::error_code ec;
    auto consider = [&] (const fs::directory_entry& de) {
        std::error_code e2;
        if (! de.is_regular_file (e2)) return;
        std::string ext = de.path().extension().string();
        for (auto& c : ext) c = (char) std::tolower ((unsigned char) c);
        if (! wanted.empty() && std::find (wanted.begin(), wanted.end(), ext) == wanted.end()) return;
        fs::path p = nameOnly ? de.path().lexically_relative (fs::path (dir)) : de.path();
        if (stripExt) p.replace_extension();
        names.push_back (p.string());
    };
    if (recursive)
        for (fs::recursive_directory_iterator it (fs::path (dir), ec), end; ! ec && it != end; it.increment (ec)) consider (*it);
    else
        for (fs::directory_iterator it (fs::path (dir), ec), end; ! ec && it != end; it.increment (ec)) consider (*it);
    std::sort (names.begin(), names.end(), [] (const std::string& a, const std::string& b) { return _stricmp (a.c_str(), b.c_str()) < 0; });

    using AddFn = void (*) (void*, const char*, void*);
    auto add = reinterpret_cast<AddFn> ((*static_cast<void* const* const*> (list))[0]);
    for (const auto& n : names) add (list, n.c_str(), nullptr);
    if (logFn) logFn ("path manager: FindFiles found " + std::to_string (names.size()) + " in " + dir);
    return names.empty() ? 0 : 1;
}

bool wildMatch (const char* p, const char* s) // case-insensitive '*' and '?'
{
    if (*p == 0) return *s == 0;
    if (*p == '*') return wildMatch (p + 1, s) || (*s != 0 && wildMatch (p, s + 1));
    if (*s == 0) return false;
    if (*p != '?' && std::tolower ((unsigned char) *p) != std::tolower ((unsigned char) *s)) return false;
    return wildMatch (p + 1, s + 1);
}

// Slot 3: EnumFiles (this, pathId, const char* subFolder, const char* mask, int attrMask, callback,
// int, int flags). For presets (0x3f3) the first int picks the place: 1 << the short form's flag. Seen in Dashboard (FL 2026): ('Dashboard\Artwork\', '*.ini', 0x1ff, cb, 0, 9).
// `callback` is a plugin object whose vtable slot 0 is
// OnFile (this, void* reserved, const char* name, const char* folder, int attr, double time, void*);
// the plugin opens folder + name. Called once per matching file, sorted by name.
void enumFiles (void*, intptr_t id, const char* sub, const char* mask, intptr_t attrMask, void* cb, int a7, int flags)
{
    // a7 and flags are 32-bit: the upper half of their stack slots is leftover junk.
    const std::size_t subLen = safeStrLen (sub), maskLen = safeStrLen (mask);
    if (subLen == (std::size_t) -1 || maskLen == (std::size_t) -1) return;
    const std::string s (sub ? sub : "", subLen), m (maskLen ? std::string (mask, maskLen) : std::string ("*"));
    char hex[24];
    std::snprintf (hex, sizeof hex, "%llx", (unsigned long long) id);
    if (logFn) logFn (std::string ("path manager: EnumFiles id=0x") + hex + " sub='" + s + "' mask='" + m + "' attr="
                      + std::to_string ((int) attrMask) + " " + std::to_string (a7) + " flags=" + std::to_string (flags));
    if (cb == nullptr || basePath.empty()) return;

    char dir[1024] {};
    const int flag = id != 0x3f3 ? -1 : a7 == 1 ? 0 : a7 == 2 ? 1 : a7 == 4 ? 2 : -1;
    if (! resolvePath (id, s, flag, dir)) return;
    std::string folder = dir;
    if (! folder.empty() && folder.back() != '\\') folder += '\\';

    // Flags: 0x08 = include subfolders (as in FindFiles); each file is reported with its own folder.
    std::vector<std::string> files; // full paths
    std::error_code ec;
    auto consider = [&] (const fs::directory_entry& de) {
        std::error_code e2;
        try
        {
            if (de.is_regular_file (e2) && wildMatch (m.c_str(), de.path().filename().string().c_str()))
                files.push_back (de.path().string());
        }
        catch (const std::system_error&) {} // a name the plugin's ANSI strings can't hold
    };
    if ((flags & 0x08) != 0)
        for (fs::recursive_directory_iterator it (fs::path (folder), ec), end; ! ec && it != end; it.increment (ec)) consider (*it);
    else
        for (fs::directory_iterator it (fs::path (folder), ec), end; ! ec && it != end; it.increment (ec)) consider (*it);
    std::sort (files.begin(), files.end(), [] (const std::string& a, const std::string& b) { return _stricmp (a.c_str(), b.c_str()) < 0; });

    using OnFile = void (*) (void*, void*, const char*, const char*, int, double, void*);
    auto onFile = reinterpret_cast<OnFile> ((*static_cast<void* const* const*> (cb))[0]);
    for (const auto& full : files)
    {
        const auto cut = full.find_last_of ('\\');
        const std::string fileFolder = full.substr (0, cut + 1), n = full.substr (cut + 1);
        WIN32_FILE_ATTRIBUTE_DATA fa {};
        double when = 0.0; // Delphi TDateTime: days since 1899-12-30
        int attr = FILE_ATTRIBUTE_NORMAL;
        if (GetFileAttributesExA (full.c_str(), GetFileExInfoStandard, &fa))
        {
            attr = (int) fa.dwFileAttributes;
            ULARGE_INTEGER t { { fa.ftLastWriteTime.dwLowDateTime, fa.ftLastWriteTime.dwHighDateTime } };
            when = (double) t.QuadPart / 864000000000.0 - 109205.0; // 1601-01-01 -> 1899-12-30
        }
        onFile (cb, nullptr, n.c_str(), fileFolder.c_str(), attr, when, nullptr);
    }
    if (logFn) logFn ("path manager: EnumFiles found " + std::to_string (files.size()) + " in " + folder);
}

// Unknown slots answer 0 like nullobj, but log their first call (slot number and first arguments).
template <int Slot> intptr_t unknownSlot (void*, intptr_t a, intptr_t b, intptr_t c)
{
    static std::atomic<bool> logged { false };
    if (! logged.exchange (true) && logFn)
        logFn ("path manager: unknown slot " + std::to_string (Slot) + " called (" + argText (a) + ", "
               + argText (b) + ", " + argText (c) + ")");
    return 0;
}

template <int... S> void fillUnknown (std::array<void*, nullobj::kSlots>& a, std::integer_sequence<int, S...>)
{
    ((a[(size_t) S + 1] = (void*) &unknownSlot<S + 1>), ...);
}

nullobj::Object* instance()
{
    static const auto vt = [] {
        auto a = nullobj::vtable();
        fillUnknown (a, std::make_integer_sequence<int, 23> {}); // slots 1..23
        a[0] = (void*) &getPathShort;
        a[2] = (void*) &findFiles;
        a[3] = (void*) &enumFiles;
        a[6] = (void*) &getPath;
        return a;
    }();
    static nullobj::Object o { vt.data() };
    return &o;
}
} // namespace pathmgr

constexpr intptr_t FHD_GetPathManager = 71; // from newer SDKs (see Dplug flp/types.d)

// ---------------------------------------------------------------------------------------------
struct Voice
{
    bool used = false;
    bool released = false;
    bool killRequested = false;
    int note = 0, channel = 0;
    TVoiceHandle handle = 0;
    float velocity = 0.0f;
    // Must outlive the voice: the plugin keeps a pointer to it (and Fruity DrumSynth Live writes to it).
    // Plugins without FPF_NewVoiceParams read the old layout, with integer pan and pitch.
    union { TVoiceParams params; TVoiceParams_Old paramsOld; };
    Voice() : params {} {}
    std::uint64_t age = 0;
};

// --- crash containment ---------------------------------------------------------------------
// Every call into the FL plugin runs under an SEH guard. If the plugin faults (access violation,
// unhandled Delphi exception, ...), the host marks it crashed, stops calling it and outputs
// silence, so the DAW keeps running.
using Thunk = void (*) (void*);
DWORD sehInvoke (Thunk fn, void* ctx)
{
    __try { fn (ctx); return 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode(); }
}

// --- mix gate ---------------------------------------------------------------------------------
// Replaces mutexes for LockMix/SuspendOutput & co. The audio thread never blocks: while any hold is
// active it outputs silence. lock() waits (bounded) for an in-progress render to finish, unless it
// is called from inside that render. Holds may be released from any thread.
class MixGate
{
public:
    void lock()
    {
        holds.fetch_add (1);
        if (GetCurrentThreadId() == renderThread.load()) return;
        const auto t0 = GetTickCount64();
        while (rendering.load() && GetTickCount64() - t0 < 250) SwitchToThread();
    }
    void unlock()
    {
        int v = holds.load();
        while (v > 0 && ! holds.compare_exchange_weak (v, v - 1)) {}
    }
    bool beginRender()
    {
        if (holds.load() > 0) return false;
        rendering.store (true);
        if (holds.load() > 0) { rendering.store (false); return false; }
        renderThread.store (GetCurrentThreadId());
        return true;
    }
    void endRender()
    {
        renderThread.store (0);
        rendering.store (false);
    }
    int heldCount() const { return holds.load(); }

    // Audio thread: gives a hold up to maxMs to end. Returns the time left, 0 if it's still held.
    double waitUntilFree (double maxMs) const
    {
        if (holds.load() == 0) return maxMs;
        LARGE_INTEGER freq, start, now;
        QueryPerformanceFrequency (&freq);
        QueryPerformanceCounter (&start);
        for (;;)
        {
            QueryPerformanceCounter (&now);
            const double left = maxMs - (double) (now.QuadPart - start.QuadPart) * 1000.0 / (double) freq.QuadPart;
            if (left <= 0.0) return 0.0;
            if (holds.load() == 0) return left;
            SwitchToThread();
        }
    }

private:
    std::atomic<int> holds { 0 };
    std::atomic<bool> rendering { false };
    std::atomic<DWORD> renderThread { 0 };
};

class WinHostedPlugin;

class Host final : public TFruityPlugHost
{
public:
    explicit Host (WinHostedPlugin& o) : owner (o)
    {
        HostVersion = 0;
        Flags = 0;
        AppHandle = nullptr;
        std::memset (WaveTables, 0, sizeof (WaveTables));
        std::memset (TempBuffers, 0, sizeof (TempBuffers));
        std::memset (Reserved, 0, sizeof (Reserved));
    }

    intptr_t _stdcall Dispatcher (TPluginTag, intptr_t id, intptr_t index, intptr_t value) override;
    void _stdcall OnParamChanged (TPluginTag, int index, int value) override;
    void _stdcall OnHint (TPluginTag, char*) override {}
    void _stdcall ComputeLRVol_Old (float& l, float& r, int pan, float vol) override { ComputeLRVol (l, r, pan / 64.0f, vol); }
    void _stdcall Voice_Release (intptr_t sender) override;
    void _stdcall Voice_Kill (intptr_t sender, BOOL killHandle) override;
    int _stdcall Voice_ProcessEvent (intptr_t sender, intptr_t eventId, intptr_t, intptr_t) override;
    void _stdcall LockMix() override { gate.lock(); }
    void _stdcall UnlockMix() override { gate.unlock(); }
    void _stdcall MIDIOut_Delayed (TPluginTag, intptr_t) override {}
    void _stdcall MIDIOut (TPluginTag, intptr_t) override {}

    void _stdcall AddWave_32FM_32FS_Ramp (void* src, void* dst, int n, float lv, float rv, float& lastL, float& lastR) override
    {
        auto* s = static_cast<const float*> (src);
        auto* d = static_cast<float*> (dst);
        if (s == nullptr || d == nullptr) { lastL = lv; lastR = rv; return; } // Fruity DrumSynth Live, empty pad
        const float dl = n > 0 ? (lv - lastL) / n : 0.0f, dr = n > 0 ? (rv - lastR) / n : 0.0f;
        for (int i = 0; i < n; ++i)
        {
            lastL += dl; lastR += dr;
            d[2 * i] += s[i] * lastL;
            d[2 * i + 1] += s[i] * lastR;
        }
        lastL = lv; lastR = rv;
    }
    void _stdcall AddWave_32FS_32FS_Ramp (void* src, void* dst, int n, float lv, float rv, float& lastL, float& lastR) override
    {
        auto* s = static_cast<const float*> (src);
        auto* d = static_cast<float*> (dst);
        if (s == nullptr || d == nullptr) { lastL = lv; lastR = rv; return; } // Fruity DrumSynth Live, empty pad
        const float dl = n > 0 ? (lv - lastL) / n : 0.0f, dr = n > 0 ? (rv - lastR) / n : 0.0f;
        for (int i = 0; i < n; ++i)
        {
            lastL += dl; lastR += dr;
            d[2 * i] += s[2 * i] * lastL;
            d[2 * i + 1] += s[2 * i + 1] * lastR;
        }
        lastL = lv; lastR = rv;
    }

    bool _stdcall LoadSample (TSampleHandle&, char* name, PWaveFormatExtensible, int) override { unsupported ("LoadSample", name); return false; }
    void* _stdcall GetSampleData (TSampleHandle, int& length) override { length = 0; return nullptr; }
    void _stdcall CloseSample (TSampleHandle) override {}
    int _stdcall GetSongMixingTime() override { return (int) GetSongMixingTime_A(); }
    double _stdcall GetSongMixingTime_A() override { return ppq.load() * kPPQ; }
    double _stdcall GetSongPlayingTime() override { return ppq.load() * kPPQ; }
    void _stdcall OnControllerChanged (TPluginTag, intptr_t, intptr_t) override {}
    void* _stdcall GetSendBuffer (intptr_t) override { return nullptr; }
    void _stdcall PlugMsg_Delayed (TPluginTag, intptr_t msg) override;
    void _stdcall PlugMsg_Kill (TPluginTag, intptr_t) override {}
    void _stdcall GetSampleInfo (TSampleHandle, PSampleInfo info) override { if (info) std::memset (info, 0, sizeof (*info)); }
    void _stdcall DistWave_32FM (int, int, void*, int, float, float, float) override {}
    void* _stdcall GetMixBuffer (int num) override { return num == 0 ? currentBuffer : nullptr; }
    void* _stdcall GetInsBuffer (TPluginTag, int) override { return nullptr; }
    bool _stdcall PromptEdit (int, int, char*, char*, int&) override { return false; }
    void _stdcall SuspendOutput() override { gate.lock(); }
    void _stdcall ResumeOutput() override { gate.unlock(); }
    void _stdcall GetSampleRegion (TSampleHandle, int, PSampleRegion r) override { if (r) std::memset (r, 0, sizeof (*r)); }
    void _stdcall ComputeLRVol (float& l, float& r, float pan, float vol) override
    {
        if (isTransistorBass) return transistorbass::computeLRVol (l, r, pan, vol);
        pan = std::clamp (pan, -1.0f, 1.0f);
        l = vol * (pan > 0.0f ? 1.0f - pan : 1.0f);
        r = vol * (pan < 0.0f ? 1.0f + pan : 1.0f);
    }
    void _stdcall LockPlugin (TPluginTag) override { gate.lock(); }
    void _stdcall UnlockPlugin (TPluginTag) override { gate.unlock(); }
    void _stdcall LockMix_Shared_Old() override { sharedLock.lock(); }
    void _stdcall UnlockMix_Shared_Old() override { sharedLock.unlock(); }
    void _stdcall GetInBuffer (TPluginTag, intptr_t, PIOBuffer b) override { if (b) { b->Buffer = nullptr; b->Flags = 0; } }
    // FPC adds every pad to the output it asks for here and crashes without one. There's one stereo output, so
    // every index is the block being rendered (null outside a render).
    void _stdcall GetOutBuffer (TPluginTag, intptr_t, PIOBuffer b) override;
    TOutVoiceHandle _stdcall TriggerOutputVoice (TVoiceParams*, intptr_t, intptr_t) override { return FVH_Null; }
    void _stdcall OutputVoice_Release (TOutVoiceHandle) override {}
    void _stdcall OutputVoice_Kill (TOutVoiceHandle) override {}
    int _stdcall OutputVoice_ProcessEvent (TOutVoiceHandle, intptr_t, intptr_t, intptr_t) override { return 0; }

    // --- Newer host methods, appended to the vtable after the old SDK's last one (slot 41).
    // Layout from Dplug's flp/types.d (Boost licence), which follows a newer Image-Line SDK.
    virtual BOOL _stdcall PromptEdit_Ex (int, int, const char*, char*, int*, int*, int*, int, int) { return FALSE; } // 42
    virtual void _stdcall SuspendOutput (TPluginTag) { gate.lock(); }   // 43
    virtual void _stdcall ResumeOutput (TPluginTag) { gate.unlock(); }  // 44

    // Spare slots: if a newer plugin calls past the known end, answer 0 instead of jumping into
    // unrelated code. Each logs its slot number once.
#define FRUITCASE_SPARE(n) virtual intptr_t _stdcall Spare##n() { spareCalled (n); return 0; }
    FRUITCASE_SPARE (45) FRUITCASE_SPARE (46) FRUITCASE_SPARE (47) FRUITCASE_SPARE (48)
    FRUITCASE_SPARE (49) FRUITCASE_SPARE (50) FRUITCASE_SPARE (51) FRUITCASE_SPARE (52)
    FRUITCASE_SPARE (53) FRUITCASE_SPARE (54) FRUITCASE_SPARE (55) FRUITCASE_SPARE (56)
    FRUITCASE_SPARE (57) FRUITCASE_SPARE (58) FRUITCASE_SPARE (59) FRUITCASE_SPARE (60)
#undef FRUITCASE_SPARE
    void spareCalled (int slot);
    void unsupported (const char* what, const char* arg); // logs the first call of a host method we don't implement

    WinHostedPlugin& owner;
    MixGate gate;
    std::recursive_mutex sharedLock; // plugin-internal multithreading (LockMix_Shared)
    std::atomic<double> ppq { 0.0 };
    void* currentBuffer = nullptr;
    bool isTransistorBass = false; // see TransistorBass.h
};

// ---------------------------------------------------------------------------------------------
class WinHostedPlugin final : public HostedPlugin
{
public:
    WinHostedPlugin (HMODULE m, fs::path dir, HostCallbacks cb)
        : module (m), flDir (std::move (dir)), callbacks (std::move (cb)), host (*this)
    {
        progPath = (flDir / "").string(); // trailing separator
        sharedPath = (flDir / "Shared" / "").string();
        host.HostVersion = fileVersionAsHostVersion (flDir / "FL64.exe");
        // Delphi plugins treat AppHandle as Application.Handle: a (hidden) top-level window they
        // parent their own windows to. Give each instance its own invisible window.
        appWindow = CreateWindowExW (WS_EX_TOOLWINDOW, L"STATIC", L"Fruitcase FL host", WS_POPUP,
                                     0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW (nullptr), nullptr);
        host.AppHandle = appWindow;
        buildWaveTables();
    }

    ~WinHostedPlugin() override
    {
        if (crashed.load())
        {
            // Don't touch a crashed plugin again: destroying or unloading it could fault again.
            // Its memory is leaked on purpose so the DAW stays alive.
            if (appWindow != nullptr) ShowWindow (appWindow, SW_HIDE);
            return;
        }
        if (plug != nullptr)
        {
            closeEditor();
            // Kill every voice first, as FL does: Sytrus destroyed with a voice still alive shows a modal
            // "If you see this, it's a bug (ReleaseBLShapes)" box. No audio thread uses this object any more.
            allNotesOff();
            FC_GUARD ("DestroyObject", plug->DestroyObject());
        }
        if (module != nullptr && ! crashed.load()) FreeLibrary (module);
        if (appWindow != nullptr) DestroyWindow (appWindow);
    }

    bool create (std::string* error)
    {
        using CreateFn = TFruityPlug* (_stdcall*) (TFruityPlugHost*, TPluginTag);
        auto fn = reinterpret_cast<CreateFn> (GetProcAddress (module, "CreatePlugInstance"));
        if (fn == nullptr) return fail (error, "not an FL plugin (no CreatePlugInstance export)");

        // Some plugins (Harmor) treat the tag as a COM-style object and call methods on it, so it
        // must never be a C++ object of ours. Use a null object backed by zeroed memory.
        TFruityPlug* created = nullptr;
        if (! guard ("CreatePlugInstance", [&] { created = fn (&host, (TPluginTag) &tagObject); }))
            return fail (error, "plugin crashed while starting");
        plug = created;
        if (plug == nullptr || plug->Info == nullptr) return fail (error, "plugin refused to create an instance");

        if (! guard ("Info", [&] {
                plug->HostTag = (TPluginTag) &tagObject;
                info_.longName = plug->Info->LongName ? plug->Info->LongName : "";
                info_.shortName = plug->Info->ShortName ? plug->Info->ShortName : "";
                info_.flags = plug->Info->Flags;
                if (numParamsOverride < 0) numParamsOverride = plug->Info->NumParams;
            }))
            return fail (error, "plugin crashed while starting");
        info_.isGenerator = (info_.flags & FPF_Generator) != 0;
        host.isTransistorBass = transistorbass::matches (info_.longName);
        info_.isDemo = (info_.flags & FPF_DemoVersion) != 0;
        info_.numParams = numParamsOverride;
        detectParamScale();
        if (std::getenv ("FRUITCASE_TRACE") != nullptr) // for disassembling a plugin's note handling
            for (int slot = 0; slot < 24; ++slot)
            {
                const auto fn = (uintptr_t) (*reinterpret_cast<void* const* const*> (plug))[slot];
                char t[64];
                std::snprintf (t, sizeof t, "plugin vtable %d: module+0x%llx", slot, (unsigned long long) (fn - (uintptr_t) module));
                log (t);
            }
        return true;
    }

    // --- HostedPlugin
    const PluginInfo& info() const override { return info_; }

    void prepare (double sr, int maxBlock) override
    {
        sampleRate = sr;
        blockSize = std::max (1, maxBlock);
        scratch.assign ((size_t) blockSize * 2, 0.0f);
        for (auto& t : temp) t.assign ((size_t) blockSize * 2 * 4, 0.0f); // generous, contiguous per buffer
        for (int i = 0; i < 4; ++i) host.TempBuffers[i] = reinterpret_cast<PWAV32FS> (temp[(size_t) i].data());

        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetSampleRate, 0, (intptr_t) std::lround (sr)));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetBlockSize, 0, blockSize));
        if (host.isTransistorBass) return prepareTransistorBass();
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetNumSends, 0, 0));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetIdleTime, 0, 33));
        timeSig = { 16, 4, kPPQ };
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetTimeSig, 0, (intptr_t) &timeSig));
        sendTempo (transport.tempo);
        // As FL does for every channel (0 = no limit). Without it some synths allow no voices at all and stay silent.
        if (info_.isGenerator) FC_GUARD ("ProcessEvent", plug->ProcessEvent (FPE_MaxPoly, 0, 0));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_ProcessMode, 0, offline ? (PM_HQ_NonRealtime | PM_IsRendering) : PM_Normal));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetEnabled, 0, 1));
    }

    void setOffline (bool isOffline) override
    {
        offline = isOffline;
        if (plug) FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_ProcessMode, 0, offline ? (PM_HQ_NonRealtime | PM_IsRendering) : PM_Normal));
    }

    void setTransport (const Transport& t) override
    {
        if (host.isTransistorBass) return setTransistorBassTransport (t);
        if (std::abs (t.tempo - transport.tempo) > 1e-6) sendTempo (t.tempo);
        if (t.playing != transport.playing) FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetPlaying, 0, t.playing ? 1 : 0));
        if (std::abs (t.ppqPosition - expectedPpq) > 0.01)
        {
            ++songJumps;
            FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SongPosChanged, 0, 0));
        }
        transport = t;
        host.ppq = t.ppqPosition;
    }

    void noteOn (int note, float velocity, int channel) override
    {
        if (! info_.isGenerator) return;
        if (host.isTransistorBass) noteOff (note, channel); // struck again: the old one ends first
        auto* v = allocVoice();
        if (v == nullptr) return;
        v->note = note; v->channel = channel;
        auto& p = v->params;
        v->velocity = std::clamp (velocity, 0.0f, 1.0f);
        lastVelocity = v->velocity;
        const bool tb = host.isTransistorBass;
        const float key = tb ? transistorbass::pitchCents (note) : voiceKeyCents (note);
        const float pitch = tb ? key : voicePitchCents (note) + bendCents;
        if (oldVoiceParams())
        {
            v->paramsOld.InitLevels = { 0, v->velocity, (int) key, 0.0f, 0.0f };
            v->paramsOld.FinalLevels = { 0, v->velocity, (int) std::lround (pitch), 0.0f, 0.0f };
        }
        else
        {
            p.InitLevels = { 0.0f, v->velocity, key, 0.0f, 0.0f };
            p.FinalLevels = { 0.0f, v->velocity, pitch, 0.0f, 0.0f };
        }
        TVoiceHandle h = 0;
        h = FVH_Null;
        FC_GUARD ("TriggerVoice", h = plug->TriggerVoice (&p, (intptr_t) (v - voices.data()) + 1));
        // FVH_Null: the plugin refused the note (e.g. an empty FPC pad). Never pass it back.
        if (h == (TVoiceHandle) FVH_Null)
        {
            if (! loggedRefusedVoice)
            {
                loggedRefusedVoice = true;
                const auto fn = (uintptr_t) (*reinterpret_cast<void* const* const*> (plug))[9]; // TriggerVoice
                char b[64];
                std::snprintf (b, sizeof b, " at module+0x%llx", (unsigned long long) (fn - (uintptr_t) module));
                log (std::string ("plugin refused a note (TriggerVoice returned FVH_Null)") + b);
            }
            *v = Voice {};
            return;
        }
        v->handle = h;
    }

    void noteOff (int note, int channel) override
    {
        for (auto& v : voices)
            if (v.used && ! v.released && v.note == note && v.channel == channel)
            {
                v.released = true;
                FC_GUARD ("Voice_Release", plug->Voice_Release (v.handle));
            }
    }

    void pitchBend (float cents) override
    {
        if (host.isTransistorBass)
        {
            FC_GUARD ("ProcessEvent", plug->ProcessEvent (FPE_MIDI_Pitch, (int) cents, 0));
            return;
        }
        // By difference: the plugin may have changed the voice's pitch itself.
        const float change = cents - bendCents;
        const int changeOld = (int) std::lround (cents) - (int) std::lround (bendCents);
        bendCents = cents;
        for (auto& v : voices)
            if (v.used)
            {
                if (oldVoiceParams()) v.paramsOld.FinalLevels.Pitch += changeOld;
                else v.params.FinalLevels.Pitch += change;
            }
    }

    bool oldVoiceParams() const { return (info_.flags & FPF_NewVoiceParams) == 0; }

    // What a plugin asks about one of its voices (FPC picks its sample layer by the velocity). Floats are
    // returned as their bits.
    int voiceQuery (intptr_t tag, intptr_t eventId) const
    {
        const auto bits = [] (float f) { int i; std::memcpy (&i, &f, sizeof i); return i; };
        const Voice* v = tag >= 1 && tag <= (intptr_t) voices.size() ? &voices[(size_t) (tag - 1)] : nullptr;
        if (host.isTransistorBass) // one voice at a time: it sounds with the velocity of the last note
        {
            if (eventId == FPV_GetVelocity) return bits (lastVelocity);
            if (eventId == FPV_GetLength || eventId == FPV_GetColor) return 0;
        }
        switch (eventId)
        {
            case FPV_GetLength:      return -1; // unknown: a DAW doesn't announce note lengths
            case FPV_GetColor:       return v ? v->channel & 15 : 0;
            case FPV_GetVelocity:    return bits (v ? v->velocity : 0.0f);
            case FPV_GetRelVelocity: return bits (0.5f);
            case FPV_GetRelTime:     return bits (1.0f);
            default:                 return 0;
        }
    }

    void midiIn (int status, int data1, int data2) override
    {
        if (! wantMidiIn || host.isTransistorBass) return; // MIDIIn upsets Transistor Bass's own sequencer
        int msg = (status & 0xff) | ((data1 & 0x7f) << 8) | ((data2 & 0x7f) << 16); // TMIDIOutMsg, port 0
        FC_GUARD ("MIDIIn", plug->MIDIIn (msg));
    }

    void allNotesOff() override
    {
        for (auto& v : voices)
            if (v.used) { endVoice (v); v = Voice {}; }
    }

    // The DAW gives the position once per block, but a block is rendered in pieces (one per MIDI event).
    void advanceSong (int samples)
    {
        if (transport.playing) host.ppq = host.ppq.load() + samples * transport.tempo / (60.0 * sampleRate);
        expectedPpq = host.ppq;
    }

    // Audio thread. Uses a channel of its own, so releasing a key never ends the same note played by the DAW.
    // The plugin sees it as colour 0, as in Fruit2Live (FPV_GetColor).
    void playPianoNotes()
    {
        constexpr int channel = 16;
        for (PianoNote p; pianoNotes.pop (p);)
        {
            noteOff (p.note, channel); // also when it's struck again without a release
            if (p.velocity > 0) noteOn (p.note, (float) p.velocity / 127.0f, channel);
        }
    }

    // Audio thread. Editing an envelope or opening a menu makes some plugins ask for a pause of a few microseconds:
    // waiting for it to end avoids a gap in the sound. At most 2 ms per block, and never more than half of the
    // block's length. A longer pause (a preset being loaded) is only waited for once.
    bool waitUntilReady (int numSamples) override
    {
        if (crashed.load()) return true;
        pauseWaitLeft = longPause ? 0.0 : std::min (2.0, 500.0 * numSamples / sampleRate);
        if (waitForPause()) return true;
        advanceSong (numSamples); // the song goes on while the plugin is busy
        return false;
    }

    bool waitForPause()
    {
        if (pauseWaitLeft > 0.0) pauseWaitLeft = host.gate.waitUntilFree (pauseWaitLeft);
        longPause = host.gate.heldCount() > 0;
        return ! longPause;
    }

    bool beginRender()
    {
        while (waitForPause())
            if (host.gate.beginRender()) return true; // else a pause began just now
        return false;
    }

    void process (const float* const* in, float* const* out, int numCh, int n) override
    {
        if (crashed.load() || ! beginRender())
        {
            advanceSong (n); // the song goes on while the plugin is busy
            for (int c = 0; c < numCh; ++c) std::fill (out[c], out[c] + n, 0.0f);
            return;
        }
        struct EndRender { MixGate& g; ~EndRender() { g.endRender(); } } endRender { host.gate };
        playPianoNotes();
        int done = 0;
        while (done < n)
        {
            const int len = std::min (n - done, blockSize);
            float* buf = scratch.data();
            auto* wav = reinterpret_cast<PWAV32FS> (buf);
            host.currentBuffer = buf;

            if (info_.flags & FPF_NoProcess)
            {
                // Controllers and visual plugins (FPF_NoProcess) never get buffers; FL doesn't call
                // their render functions (doing so raises Delphi's "Abstract Error"). Effects pass through.
                for (int i = 0; i < len; ++i)
                {
                    const bool pass = ! info_.isGenerator && in != nullptr && numCh > 0;
                    buf[2 * i]     = pass ? in[0][done + i] : 0.0f;
                    buf[2 * i + 1] = pass ? in[numCh > 1 ? 1 : 0][done + i] : 0.0f;
                }
            }
            else if (info_.isGenerator)
            {
                std::fill (buf, buf + 2 * len, 0.0f);
                int rendered = len;
                FC_GUARD ("Gen_Render", plug->Gen_Render (wav, rendered)); // may render less; the rest stays silent
            }
            else
            {
                for (int i = 0; i < len; ++i)
                {
                    buf[2 * i]     = in != nullptr && numCh > 0 ? in[0][done + i] : 0.0f;
                    buf[2 * i + 1] = in != nullptr ? in[numCh > 1 ? 1 : 0][done + i] : 0.0f;
                }
                FC_GUARD ("Eff_Render", plug->Eff_Render (wav, wav, len));
            }

            if (host.isTransistorBass)
                for (int i = 0; i < 2 * len; ++i) buf[i] = transistorbass::saturate (buf[i]);

            for (int i = 0; i < len; ++i)
            {
                if (numCh > 0) out[0][done + i] = buf[2 * i];
                if (numCh > 1) out[1][done + i] = buf[2 * i + 1];
            }
            host.currentBuffer = nullptr;
            done += len;
            advanceSong (len);
        }
        finishKilledVoices();
        deliverDelayedMessages();
    }

    int numParams() const override { return numParamsOverride; }

    std::string paramName (int index) const override
    {
        char buf[512] {};
        FC_GUARD ("GetName", plug->GetName (FPN_Param, index, 0, buf));
        return buf;
    }

    std::string paramText (int index) const override
    {
        char buf[512] {};
        FC_GUARD ("GetName", plug->GetName (FPN_ParamValue, index, paramRawValue (index), buf));
        return buf;
    }

    // Older plugins (GMS, Morphine, Minisynth, Toxic Biohazard) take REC_FromMIDI values on the SDK's 0..65536 scale
    // instead of 0..2^30. For them 65536 translates to the maximum (256) and 2^30 overflows to a negative number.
    void detectParamScale()
    {
        int seen = 0, old = 0;
        for (int i = 0; i < numParamsOverride && seen < 16; ++i)
        {
            if (paramIsFloat (i)) continue;
            int lo = 0, mid = 0, hi = 0;
            if (! FC_GUARD ("ProcessParam", lo = plug->ProcessParam (i, 0, REC_FromMIDI);
                                            mid = plug->ProcessParam (i, kFromMidiMaxOld, REC_FromMIDI);
                                            hi = plug->ProcessParam (i, kFromMidiMax, REC_FromMIDI)))
                return;
            if (hi == lo) continue;
            ++seen;
            if (mid > lo && hi < lo) ++old;
        }
        if (seen > 0 && old == seen) { fromMidiMax = kFromMidiMaxOld; log ("parameters use the old 0..65536 scale"); }
    }

    void setParamNormalized (int index, float v) override
    {
        const int midi = (int) std::lround (std::clamp ((double) v, 0.0, 1.0) * fromMidiMax);
        FC_GUARD ("ProcessParam", plug->ProcessParam (index, midi, REC_FromMIDI | REC_UpdateValue | REC_UpdateControl));
    }

    bool paramIsFloat (int index) const override
    {
        intptr_t r = 0;
        FC_GUARD ("GetParamInfo", r = plug->Dispatcher (FPD_GetParamInfo, index, 0));
        return (r & PI_Float) != 0;
    }

    std::int32_t paramRawValue (int index) const override
    {
        int r = 0;
        FC_GUARD ("ProcessParam", r = plug->ProcessParam (index, 0, REC_GetValue));
        return r;
    }

    float paramNormalized (int index) const override
    {
        // REC_FromMIDI without REC_UpdateValue translates 0..fromMidiMax to the plugin's raw range
        // without applying it. Map the current raw value back linearly through the endpoints.
        const bool isFloat = paramIsFloat (index);
        auto asNum = [isFloat] (std::int32_t raw) {
            if (! isFloat) return (double) raw;
            float f;
            std::memcpy (&f, &raw, 4);
            return (double) f;
        };
        int rlo = 0, rhi = 0;
        if (! FC_GUARD ("ProcessParam", rlo = plug->ProcessParam (index, 0, REC_FromMIDI);
                                        rhi = plug->ProcessParam (index, fromMidiMax, REC_FromMIDI)))
            return -1.0f;
        const double lo = asNum (rlo), hi = asNum (rhi);
        const double cur = asNum (paramRawValue (index));
        if (! std::isfinite (lo) || ! std::isfinite (hi) || std::abs (hi - lo) < 1e-12) return -1.0f;
        return (float) std::clamp ((cur - lo) / (hi - lo), 0.0, 1.0);
    }

    std::vector<std::uint8_t> saveState() override
    {
        MemoryStream s;
        FC_GUARD ("SaveRestoreState", plug->SaveRestoreState (&s, TRUE));
        return std::move (s.data);
    }

    bool restoreState (const std::vector<std::uint8_t>& data) override
    {
        MemoryStream s (data);
        allNotesOff();
        FC_GUARD ("SaveRestoreState", plug->SaveRestoreState (&s, FALSE));
        return true;
    }

    void loadFile (const std::string& path) override
    {
        allNotesOff();
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_LoadFile, 0, (intptr_t) path.c_str()));
    }

    bool openEditor (void* parent) override
    {
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_ShowEditor, 0, (intptr_t) parent));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetEnabled, 0, 1)); // as Fruit2Live does, for the window's piano
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetFocus, 0, 1));
        editorOpen = plug->EditorHandle != nullptr;
        if (editorOpen) ShowWindow ((HWND) plug->EditorHandle, SW_SHOW);
        return editorOpen;
    }

    void closeEditor() override
    {
        if (! editorOpen) return;
        if (crashed.load())
        {
            // Park the dead plugin's window under our hidden window so the DAW destroying its own
            // window never sends messages into the crashed plugin.
            if (plug != nullptr && plug->EditorHandle != nullptr)
            {
                ShowWindow ((HWND) plug->EditorHandle, SW_HIDE);
                SetParent ((HWND) plug->EditorHandle, appWindow);
            }
            editorOpen = false;
            return;
        }
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_ShowEditor, 0, 0));
        editorOpen = false;
    }

    bool editorSize (int& w, int& h) const override
    {
        RECT r {};
        if (plug == nullptr || plug->EditorHandle == nullptr || ! GetWindowRect ((HWND) plug->EditorHandle, &r)) return false;
        w = r.right - r.left;
        h = r.bottom - r.top;
        return true;
    }

    void moveEditor (int x, int y) override
    {
        if (plug != nullptr && plug->EditorHandle != nullptr)
            SetWindowPos ((HWND) plug->EditorHandle, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void idle() override
    {
        if (wantIdle) FC_GUARD ("Idle", plug->Idle_Public());
    }

    int latencySamples() const override { return latency; }
    int songJumpsSent() const override { return songJumps; }

    // --- called by Host
    intptr_t hostDispatcher (intptr_t id, intptr_t index, intptr_t value);
    void onParamChanged (int index) { if (callbacks.paramChangedByPlugin) callbacks.paramChangedByPlugin (index); }
    void onVoiceKill (intptr_t tag, bool killHandle)
    {
        if (tag < 1 || tag > kMaxVoices) return;
        auto& v = voices[(size_t) tag - 1];
        if (! v.used) return;
        v.killRequested = true;
        killHandleRequested |= killHandle; // handled after render; never re-enter the plugin here
        v.released = true;
        pendingKillHandle[(size_t) tag - 1] = killHandle;
    }
    void onVoiceRelease (intptr_t tag)
    {
        if (host.isTransistorBass && tag >= 1 && tag <= kMaxVoices) voices[(size_t) tag - 1].released = true;
    }
    void queueDelayedMessage (intptr_t msg)
    {
        std::lock_guard<std::mutex> l (msgLock);
        if (delayedMsgs.size() < 1024) delayedMsgs.push_back (msg);
    }
    void log (const std::string& s) { if (callbacks.log) callbacks.log (s); }

private:
    static bool fail (std::string* error, const char* why) { if (error) *error = why; return false; }

    void sendTempo (double bpm)
    {
        const float tempo = (float) bpm;
        const float samplesPerTick = (float) (sampleRate * 60.0 / (bpm * kPPQ));
        FC_GUARD ("ProcessEvent", plug->ProcessEvent (FPE_Tempo, (int) bitsOf (tempo), (int) std::lround (samplesPerTick)));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetSamplesPerTick, 0, bitsOf (samplesPerTick)));
        transport.tempo = bpm;
    }

    // --- Transistor Bass (see TransistorBass.h): what Fruit2Live tells it about the song, in the same order.
    void prepareTransistorBass()
    {
        sendTransistorBassTempo (transport.tempo);
        tempoSynced = false; // sent again with the song's tempo when the audio starts
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_ProcessMode, 0, offline ? (PM_HQ_NonRealtime | PM_IsRendering) : PM_Normal));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetEnabled, 0, 1));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_Flush, 0, 0));
        FC_GUARD ("Dispatcher", plug->Dispatcher (kPluginLoaded, 0, 0));
    }

    void sendTransistorBassTempo (double bpm)
    {
        const float tempo = (float) bpm;
        const float samplesPerTick = (float) (sampleRate * 60.0 / (bpm * kPPQ));
        FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetSamplesPerTick, 0, bitsOf (samplesPerTick)));
        FC_GUARD ("ProcessEvent", plug->ProcessEvent (FPE_Tempo, (int) bitsOf (tempo), (int) (samplesPerTick + 0.5f)));
        transport.tempo = bpm;
    }

    void setTransistorBassTransport (const Transport& t)
    {
        if (! tempoSynced || std::abs (t.tempo - transport.tempo) > 0.01) sendTransistorBassTempo (t.tempo);
        tempoSynced = true;
        const double tempoSent = transport.tempo;
        const auto positionChanged = [this] {
            ++songJumps;
            FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SongPosChanged, 0, 0));
        };
        if (t.playing != transport.playing)
        {
            FC_GUARD ("Dispatcher", plug->Dispatcher (FPD_SetPlaying, 0, t.playing ? 1 : 0));
            if (t.playing) // its sequencer starts with the song
            {
                sendTransistorBassTempo (tempoSent);
                positionChanged();
            }
        }
        if (t.playing && std::abs (t.ppqPosition - expectedPpq) > 1.0) positionChanged();
        transport = t;
        transport.tempo = tempoSent;
        host.ppq = t.ppqPosition;
    }

    // Ends a voice at once. Release comes first, as in FL: Kepler keeps sounding forever when a held voice is
    // killed without it.
    void endVoice (Voice& v)
    {
        if (! v.released) FC_GUARD ("Voice_Release", plug->Voice_Release (v.handle));
        v.released = true;
        // The plugin may have ended the voice itself, with its handle already freed: don't kill it twice.
        if (v.killRequested && ! pendingKillHandle[(size_t) (&v - voices.data())]) return;
        FC_GUARD ("Voice_Kill", plug->Voice_Kill (v.handle));
    }

    Voice* allocVoice()
    {
        Voice* oldest = nullptr;
        for (auto& v : voices)
        {
            if (! v.used) { v = Voice {}; v.used = true; v.age = ++voiceClock; return &v; }
            if (oldest == nullptr || v.age < oldest->age) oldest = &v;
        }
        // All slots busy: steal the oldest voice.
        endVoice (*oldest);
        *oldest = Voice {};
        oldest->used = true;
        oldest->age = ++voiceClock;
        return oldest;
    }

    void finishKilledVoices()
    {
        for (size_t i = 0; i < voices.size(); ++i)
        {
            auto& v = voices[i];
            if (! v.used || ! v.killRequested) continue;
            if (pendingKillHandle[i]) FC_GUARD ("Voice_Kill", plug->Voice_Kill (v.handle));
            pendingKillHandle[i] = false;
            v = Voice {};
        }
        killHandleRequested = false;
    }

    void deliverDelayedMessages()
    {
        std::vector<intptr_t> msgs;
        {
            std::lock_guard<std::mutex> l (msgLock);
            if (delayedMsgs.empty()) return;
            msgs.swap (delayedMsgs);
        }
        for (auto m : msgs) FC_GUARD ("MsgIn", plug->MsgIn (m));
    }

    void buildWaveTables()
    {
        // Obsolete in the SDK but still part of the host contract: sine, triangle, square, saw, analog saw, noise.
        std::uint32_t seed = 0x1234567u;
        for (int t = 0; t < kWaveTables; ++t)
        {
            auto& w = waveTables[(size_t) t];
            w.resize (WaveT_Size);
            for (int i = 0; i < WaveT_Size; ++i)
            {
                const double ph = (double) i / WaveT_Size;
                double s = 0.0;
                switch (t)
                {
                    case 0: s = std::sin (2.0 * 3.14159265358979 * ph); break;
                    case 1: s = ph < 0.25 ? 4 * ph : ph < 0.75 ? 2 - 4 * ph : 4 * ph - 4; break;
                    case 2: s = ph < 0.5 ? 1.0 : -1.0; break;
                    case 3: s = 2.0 * ph - 1.0; break;
                    case 4: for (int h = 1; h <= 32; ++h) s += std::sin (2.0 * 3.14159265358979 * h * ph) / h * (h % 2 ? 1 : -1); s *= 2.0 / 3.14159265358979; break;
                    default: seed = seed * 1664525u + 1013904223u; s = (seed >> 8) / 8388608.0 - 1.0; break;
                }
                w[(size_t) i] = (float) s;
            }
            host.WaveTables[t] = reinterpret_cast<PWaveT> (w.data());
        }
    }

    friend class Host;

public:
    bool isCrashed() const override { return crashed.load(); }

private:
    template <typename F>
    bool guard (const char* what, F&& f) const
    {
        if (crashed.load()) return false;
        using Fn = std::remove_reference_t<F>;
        const DWORD code = sehInvoke ([] (void* p) { (*static_cast<Fn*> (p))(); }, (void*) &f);
        if (code == 0) return true;
        crashed.store (true);
        char buf[160];
        std::snprintf (buf, sizeof buf, "plugin crashed in %s (exception 0x%08lx); it has been disabled", what, code);
        if (callbacks.log) callbacks.log (buf);
        if (callbacks.crashed) callbacks.crashed (buf);
        return false;
    }

    mutable std::atomic<bool> crashed { false };

    struct TagObject { void* const* vtbl; std::uint8_t zeros[1024]; };
    TagObject tagObject { nullobj::vtable().data(), {} };
    HMODULE module = nullptr;
    HWND appWindow = nullptr;
    fs::path flDir;
    std::string progPath, sharedPath;
    HostCallbacks callbacks;
    Host host;
    TFruityPlug* plug = nullptr;
    PluginInfo info_;

    double sampleRate = 44100.0;
    int blockSize = 512;
    bool offline = false;
    bool editorOpen = false;
    bool wantIdle = true;
    std::atomic<bool> wantMidiIn { false }; // FHD_WantMIDIInput
    PluginPianoNotes pianoNotes;            // FHD_NoteOn, FHD_NoteOff, FHD_NoteOnOff
    int latency = 0;
    int songJumps = 0;
    int fromMidiMax = kFromMidiMax; // full scale of REC_FromMIDI for this plugin
    int numParamsOverride = -1;
    float bendCents = 0.0f;
    float lastVelocity = 0.5f;  // Transistor Bass
    bool tempoSynced = false;   // Transistor Bass
    double pauseWaitLeft = 0.0; // ms the current block may still wait for a pause to end
    bool longPause = false;     // the last wait ran out
    Transport transport;
    double expectedPpq = 0.0;
    TTimeSigInfo timeSig {};

    std::vector<float> scratch;
    std::array<std::vector<float>, 4> temp;
    std::array<std::vector<float>, kWaveTables> waveTables;

    std::array<Voice, kMaxVoices> voices {};
    std::array<bool, kMaxVoices> pendingKillHandle {};
    bool killHandleRequested = false;
    std::uint64_t voiceClock = 0;

    std::mutex msgLock;
    std::vector<intptr_t> delayedMsgs;
    std::set<intptr_t> loggedUnknown;
    std::string locatedFile; // FHD_LocateDataFile result (must outlive the call)
    int traced = 0;
    bool loggedRefusedVoice = false;
};

// ---------------------------------------------------------------------------------------------
intptr_t _stdcall Host::Dispatcher (TPluginTag, intptr_t id, intptr_t index, intptr_t value)
{
    return owner.hostDispatcher (id, index, value);
}

void _stdcall Host::OnParamChanged (TPluginTag, int index, int) { owner.onParamChanged (index); }
void _stdcall Host::Voice_Release (intptr_t sender) { owner.onVoiceRelease (sender); }
void _stdcall Host::Voice_Kill (intptr_t sender, BOOL killHandle) { owner.onVoiceKill (sender, killHandle != FALSE); }
void _stdcall Host::GetOutBuffer (TPluginTag, intptr_t, PIOBuffer b)
{
    if (b == nullptr) return;
    b->Buffer = owner.info().isGenerator ? static_cast<decltype (b->Buffer)> (currentBuffer) : nullptr;
    b->Flags = 0;
}
int _stdcall Host::Voice_ProcessEvent (intptr_t sender, intptr_t eventId, intptr_t, intptr_t) { return owner.voiceQuery (sender, eventId); }
void _stdcall Host::PlugMsg_Delayed (TPluginTag, intptr_t msg) { owner.queueDelayedMessage (msg); }
void Host::spareCalled (int slot) { owner.log ("plugin called unknown host method in vtable slot " + std::to_string (slot)); }
void Host::unsupported (const char* what, const char* arg)
{
    static std::atomic<int> logged { 0 };
    if (logged.fetch_add (1) >= 8) return;
    const std::size_t n = pathmgr::safeStrLen (arg);
    owner.log (std::string ("plugin called unimplemented host method ") + what + " ("
               + (n == 0 || n == (std::size_t) -1 ? std::string() : std::string (arg, n)) + ")");
}

intptr_t WinHostedPlugin::hostDispatcher (intptr_t id, intptr_t index, intptr_t value)
{
    // Diagnostics: with FRUITCASE_TRACE set, log every call (first 200), handled ids included.
    static const bool trace = GetEnvironmentVariableA ("FRUITCASE_TRACE", nullptr, 0) > 0;
    if (trace && traced < 200)
    {
        ++traced;
        log ("trace: host dispatcher id " + std::to_string (id) + " index " + std::to_string (index) + " value " + std::to_string (value));
    }
    switch (id)
    {
        // index = folder kind: 7 = FL's shared DLL folder (FLEX's engines load oggio_x64.dll and
        // EasyFLAC_x64.dll from it), anything else = FL's folder.
        case FHD_GetProgPath:       return (intptr_t) (index == 7 ? sharedPath.c_str() : progPath.c_str());
        case FHD_GetInstance:       return (intptr_t) module;
        case FHD_GetMainFormHandle: return 0;
        case FHD_WantIdle:          wantIdle = value != 0; return 0;
        case FHD_WantMIDIInput:     wantMidiIn = value != 0; return 0;
        // The piano in the plugin's own window: played by the next block (playPianoNotes).
        case FHD_NoteOn:            pianoNotes.noteOn (index, value); return 0;
        case FHD_NoteOff:           pianoNotes.noteOff (index); return 0;
        case FHD_NoteOnOff:         pianoNotes.noteOnOff (index, value); return 0;
        case FHD_SetNumParams:      numParamsOverride = (int) value; info_.numParams = (int) value;
                                    if (callbacks.paramNamesChanged) callbacks.paramNamesChanged();
                                    return 0;
        case FHD_NamesChanged:      if (callbacks.paramNamesChanged) callbacks.paramNamesChanged(); return 0;
        case FHD_EditorResized:
        {
            int w = 0, h = 0;
            if (editorSize (w, h) && callbacks.editorResized) callbacks.editorResized (w, h);
            return 0;
        }
        case FHD_SetLatency:        latency = (int) value; if (callbacks.latencyChanged) callbacks.latencyChanged (latency); return 0;
        case FHD_DebugLogMsg:       log (std::string ("plugin: ") + (value ? (const char*) value : "")); return 0;
        case FHD_GetMixingTime:
        case FHD_GetPlaybackTime:
        {
            if (value == 0) return 0;
            auto* t = reinterpret_cast<PFPTime> (value);
            const double beats = host.ppq.load();
            if (host.isTransistorBass)
            {
                t->t = transistorbass::songTime (index, beats, transport.tempo);
                t->t2 = 0.0;
                return 0;
            }
            t->t = index == 0 ? beats : beats * 60000.0 / transport.tempo;
            t->t2 = 0.0;
            return 1;
        }
        case FHD_GetTimeMul:        return host.isTransistorBass ? transistorbass::timeMultiplier() : 0;
        case FHD_GetPathManager:
            pathmgr::basePath = (flDir / "").string();
            pathmgr::logFn = callbacks.log;
            return (intptr_t) pathmgr::instance();
        case FHD_MsgBox:
        {
            std::string all = index ? (const char*) index : "";
            const auto bar = all.find ('|');
            const auto title = bar == std::string::npos ? std::string ("Fruitcase") : all.substr (0, bar);
            const auto text = bar == std::string::npos ? all : all.substr (bar + 1);
            if (callbacks.messageBox) return callbacks.messageBox (title, text, (int) value);
            return MessageBoxA (nullptr, text.c_str(), title.c_str(), (UINT) value | MB_TOPMOST);
        }
        case FHD_LocateDataFile:
        {
            // Value = simple file name; answer a full path if it exists under FL's data folders.
            const std::size_t len = pathmgr::safeStrLen ((const void*) value);
            std::string name = len == 0 || len == (std::size_t) -1 ? std::string() : std::string ((const char*) value, len);
            log ("locate data file '" + name + "'");
            // Presets name FL's own files as "%FLStudioFactoryData%\\Data\\Patches\\..." (FPC's samples).
            static const std::string factory = "%FLStudioFactoryData%\\";
            if (name.size() > factory.size() && _strnicmp (name.c_str(), factory.c_str(), factory.size()) == 0)
                name.erase (0, factory.size());
            if (name.empty()) return 0;
            for (const char* sub : { "", "Data", "Data/Patches", "Plugins/Fruity/Generators", "Plugins/Fruity/Effects" })
            {
                const auto f = (flDir / sub / name).make_preferred();
                std::error_code ec;
                if (fs::exists (f, ec)) { locatedFile = f.string(); return (intptr_t) locatedFile.c_str(); }
            }
            return 0;
        }
        case FHD_CheckProdCode:     // reserved by Image-Line; licensing-related. Never faked.
        default:
            if (loggedUnknown.insert (id).second)
                log ("unhandled host dispatcher id " + std::to_string (id) + " (index " + std::to_string (index) + ")");
            return 0;
    }
}

} // namespace

std::unique_ptr<HostedPlugin> HostedPlugin::load (const fs::path& dll, const fs::path& flInstallDir,
                                                  HostCallbacks callbacks, std::string* error)
{
    // Let the plugin find its own dependencies (its folder, FL's Shared folder) without changing
    // the DAW's global DLL search path more than adding FL's Shared directory.
    static const DLL_DIRECTORY_COOKIE sharedCookie = AddDllDirectory ((flInstallDir / "Shared").c_str());
    (void) sharedCookie;

    HMODULE m = LoadLibraryExW (dll.c_str(), nullptr,
                                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (m == nullptr)
    {
        if (error) *error = "LoadLibrary failed (error " + std::to_string (GetLastError()) + ")";
        return nullptr;
    }

    auto p = std::make_unique<WinHostedPlugin> (m, flInstallDir, std::move (callbacks));
    if (! p->create (error)) return nullptr;
    return p;
}

} // namespace fruitcase::flhost
