
#include "libslic3r/libslic3r.h"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"

#include <jni.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <dlfcn.h>
#endif

namespace stdfs = std::filesystem;

namespace {

using namespace Slic3r;

// #### SETTINGS ####

// Quorum (like libGDX) is Y-up; slicers are Z-up. Rotating +90 degrees about X
// maps (x, y, z) -> (x, -z, y), which keeps triangle winding (so normals stay
// pointing outward). Set to false if your meshes are already Z-up.
constexpr bool kConvertYUpToZUp = true;

// Used for whichever of printer / process / filament no file was given for.
// These are OrcaSlicer's own system preset names (the "name" in their JSON).
const char* const kDefaultMachine  = "Bambu Lab P2S 0.4 nozzle";
const char* const kDefaultProcess  = "0.20mm Standard @BBL P2S";
const char* const kDefaultFilament = "Generic PLA @BBL P2S";

// OrcaSlicer's resources folder, next to this library.
const char* const kResourcesFolderName = "resources";

// G-code name used when Quorum gives no model name.
const char* const kDefaultGcodeName = "QuorumModel";

std::mutex g_mutex;          // one slice at a time; guards everything below
bool       g_initialized = false;
std::unique_ptr<PresetBundle>            g_resolver;        // loads bundled vendor profiles
std::map<int, DynamicPrintConfig>        g_defaultPresets;  // by Preset::Type, resolved once
std::optional<DynamicPrintConfig>        g_defaultConfig;   // full config of the default presets

// Thrown inside the bridge, turned into a java.lang.RuntimeException at the
// JNI boundary. C++ exceptions must never cross into the JVM.
struct SliceError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------------------
// Strings: Java strings are UTF-16. Windows paths are UTF-16, POSIX are UTF-8.
// libslic3r takes UTF-8 std::strings everywhere, including paths on Windows.
// (GetStringUTFChars returns *modified* UTF-8, which is wrong for characters
// outside the BMP, so convert from UTF-16 ourselves.)
// ---------------------------------------------------------------------------

std::string Utf16ToUtf8(const std::u16string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        uint32_t c = in[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < in.size() &&
            in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;  // lone surrogate
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::u16string Utf8ToUtf16(const std::string& in) {
    std::u16string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        unsigned char b = static_cast<unsigned char>(in[i]);
        uint32_t c;
        size_t extra;
        if (b < 0x80)                { c = b;        extra = 0; }
        else if ((b & 0xE0) == 0xC0) { c = b & 0x1F; extra = 1; }
        else if ((b & 0xF0) == 0xE0) { c = b & 0x0F; extra = 2; }
        else if ((b & 0xF8) == 0xF0) { c = b & 0x07; extra = 3; }
        else                         { out += u'�'; ++i; continue; }
        bool bad = false;
        for (size_t k = 1; k <= extra; ++k) {
            if (i + k >= in.size() ||
                (static_cast<unsigned char>(in[i + k]) & 0xC0) != 0x80) { bad = true; break; }
            c = (c << 6) | (static_cast<unsigned char>(in[i + k]) & 0x3F);
        }
        if (bad) { out += u'�'; ++i; continue; }
        i += extra + 1;
        if (c >= 0x10000) {
            c -= 0x10000;
            out += static_cast<char16_t>(0xD800 + (c >> 10));
            out += static_cast<char16_t>(0xDC00 + (c & 0x3FF));
        } else {
            out += static_cast<char16_t>(c);
        }
    }
    return out;
}

// Java string -> UTF-16. Returns empty for null.
std::u16string JavaToUtf16(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const jsize length = env->GetStringLength(s);
    std::u16string out(static_cast<size_t>(length), u'\0');
    if (length > 0)
        env->GetStringRegion(s, 0, length, reinterpret_cast<jchar*>(&out[0]));
    return out;
}

std::string JavaToUtf8(JNIEnv* env, jstring s) { return Utf16ToUtf8(JavaToUtf16(env, s)); }

stdfs::path Utf16ToPath(const std::u16string& s) {
#ifdef _WIN32
    return stdfs::path(std::wstring(s.begin(), s.end()));
#else
    return stdfs::path(Utf16ToUtf8(s));
#endif
}

std::u16string PathToUtf16(const stdfs::path& p) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    return std::u16string(w.begin(), w.end());
#else
    return Utf8ToUtf16(p.native());
#endif
}

// UTF-8 path: what libslic3r expects, and readable in error messages.
std::string Show(const stdfs::path& p) { return Utf16ToUtf8(PathToUtf16(p)); }

stdfs::path Utf8ToPath(const std::string& s) { return Utf16ToPath(Utf8ToUtf16(s)); }

jstring NewJavaString(JNIEnv* env, const std::u16string& s) {
    return env->NewString(reinterpret_cast<const jchar*>(s.data()),
                          static_cast<jsize>(s.size()));
}

jstring NewJavaString(JNIEnv* env, const std::string& utf8) {
    return NewJavaString(env, Utf8ToUtf16(utf8));
}

void ThrowJava(JNIEnv* env, const char* className, const std::string& message) {
    if (env->ExceptionCheck()) return;  // keep the first exception
    jclass cls = env->FindClass(className);
    if (cls == nullptr) return;         // FindClass already threw
    // ThrowNew wants modified UTF-8; going through NewString keeps any
    // non-ASCII text in the message intact.
    jmethodID ctor = env->GetMethodID(cls, "<init>", "(Ljava/lang/String;)V");
    jstring jmsg = NewJavaString(env, Utf8ToUtf16(message));
    if (ctor != nullptr && jmsg != nullptr) {
        jobject ex = env->NewObject(cls, ctor, jmsg);
        if (ex != nullptr) env->Throw(static_cast<jthrowable>(ex));
    }
}

// String[] -> UTF-8 strings. Returns empty for null.
std::vector<std::string> JavaToStrings(JNIEnv* env, jobjectArray array, const char* what) {
    std::vector<std::string> out;
    if (array == nullptr) return out;
    const jsize n = env->GetArrayLength(array);
    out.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        auto s = static_cast<jstring>(env->GetObjectArrayElement(array, i));
        if (env->ExceptionCheck()) throw SliceError(std::string("Could not read the ") + what + ".");
        if (s == nullptr)
            throw SliceError(std::string("Entry ") + std::to_string(i) + " of the " + what + " is undefined.");
        out.push_back(JavaToUtf8(env, s));
        env->DeleteLocalRef(s);
    }
    return out;
}

// Split "a.json;b.json" and drop blanks.
std::vector<std::u16string> SplitList(const std::u16string& s) {
    std::vector<std::u16string> parts;
    std::u16string cur;
    auto flush = [&] {
        size_t b = cur.find_first_not_of(u" \t\r\n");
        size_t e = cur.find_last_not_of(u" \t\r\n");
        if (b != std::u16string::npos) parts.push_back(cur.substr(b, e - b + 1));
        cur.clear();
    };
    for (char16_t c : s) {
        if (c == u';' || c == u'\n') flush();
        else cur += c;
    }
    flush();
    return parts;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool IsFile(const stdfs::path& p) {
    std::error_code ec;
    return !p.empty() && stdfs::is_regular_file(p, ec);
}

bool IsDir(const stdfs::path& p) {
    std::error_code ec;
    return !p.empty() && stdfs::is_directory(p, ec);
}

std::string FormatNumber(double v) {
    std::ostringstream s;
    s << v;
    return s.str();
}

// #### LOADING ####

// Any address inside this library, to ask the OS which file it was loaded from.
const char g_moduleMarker = 0;

stdfs::path LibraryFolder() {
#ifdef _WIN32
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&g_moduleMarker), &module))
        throw SliceError("Could not find the folder the slicer library was loaded from.");
    std::wstring buffer(32768, L'\0');
    const DWORD n = GetModuleFileNameW(module, &buffer[0], static_cast<DWORD>(buffer.size()));
    if (n == 0 || n >= buffer.size())
        throw SliceError("Could not find the folder the slicer library was loaded from.");
    buffer.resize(n);
    return stdfs::path(buffer).parent_path();
#else
    Dl_info info{};
    if (dladdr(static_cast<const void*>(&g_moduleMarker), &info) == 0 || info.dli_fname == nullptr)
        throw SliceError("Could not find the folder the slicer library was loaded from.");
    return stdfs::absolute(stdfs::path(info.dli_fname)).parent_path();
#endif
}

// Caller holds g_mutex.
void EnsureInitialized() {
    if (g_initialized) return;

    const stdfs::path resources = LibraryFolder() / kResourcesFolderName;
    if (!IsDir(resources / "profiles"))
        throw SliceError("OrcaSlicer's resources were not found at " + Show(resources) +
                         ". The 'resources' folder from OrcaSlicer must sit next to the slicer library.");
    set_resources_dir(Show(resources));

    // Keep libslic3r away from the user's own OrcaSlicer data folder: with an
    // empty data folder it reads the bundled profiles in resources.
    std::error_code ec;
    const stdfs::path work = stdfs::temp_directory_path(ec) / "QuorumSlicer";
    stdfs::create_directories(work / "data", ec);
    stdfs::create_directories(work / "temp", ec);
    set_data_dir(Show(work / "data"));
    set_temporary_dir(Show(work / "temp"));

    set_logging_level(1);  // errors only; libslic3r logs a lot at info level

    g_resolver = std::make_unique<PresetBundle>();
    g_initialized = true;
}

// #### PRESETS ####

const char* TypeName(Preset::Type type) {
    switch (type) {
    case Preset::TYPE_PRINTER:  return "machine";
    case Preset::TYPE_PRINT:    return "process";
    case Preset::TYPE_FILAMENT: return "filament";
    default:                    return "preset";
    }
}

// A system preset by name, flattened (inherits and includes resolved).
// Caller holds g_mutex and has called EnsureInitialized.
DynamicPrintConfig ResolveSystemPreset(Preset::Type type, const std::string& name) {
    DynamicPrintConfig config;
    std::string error;
    if (!g_resolver->resolve_system_preset(config, type, name,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent, error))
        throw SliceError(std::string("Could not load the ") + TypeName(type) + " preset '" + name +
                         "' from OrcaSlicer's profiles: " + error);
    return config;
}

const DynamicPrintConfig& DefaultPreset(Preset::Type type) {
    auto it = g_defaultPresets.find(static_cast<int>(type));
    if (it != g_defaultPresets.end()) return it->second;
    const char* name = type == Preset::TYPE_PRINTER ? kDefaultMachine
                     : type == Preset::TYPE_PRINT   ? kDefaultProcess
                                                    : kDefaultFilament;
    return g_defaultPresets.emplace(static_cast<int>(type), ResolveSystemPreset(type, name)).first->second;
}

struct LoadedPreset {
    Preset::Type       type = Preset::TYPE_INVALID;
    std::string        name;
    DynamicPrintConfig config;
};

// One OrcaSlicer preset JSON (machine, process or filament).
//   "from": "system"  -> the bundled preset of the same name, plus this file's values
//   "inherits": X     -> the bundled preset X, plus this file's values
//   neither           -> only this file's values (libslic3r's defaults fill the rest)
LoadedPreset LoadPresetFile(const stdfs::path& file) {
    if (!IsFile(file))
        throw SliceError("Settings file not found: " + Show(file));

    DynamicPrintConfig fileConfig;
    std::map<std::string, std::string> keyValues;
    std::string reason;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::EnableSilent};
    // false: "inherits" and "include" go into keyValues, not into the config.
    fileConfig.load_from_json(Show(file), substitutions, false, keyValues, reason);
    if (!reason.empty())
        throw SliceError("Could not read the settings file " + Show(file) + ": " + reason);

    LoadedPreset preset;
    const std::string type = ToLower(keyValues[BBL_JSON_KEY_TYPE]);
    if (type == "machine" || type == "printer") preset.type = Preset::TYPE_PRINTER;
    else if (type == "process" || type == "print") preset.type = Preset::TYPE_PRINT;
    else if (type == "filament") preset.type = Preset::TYPE_FILAMENT;
    else
        throw SliceError("The settings file " + Show(file) +
                         " needs \"type\": \"machine\", \"process\" or \"filament\".");

    preset.name = keyValues[BBL_JSON_KEY_NAME];
    if (preset.name.empty()) preset.name = Show(file.stem());
    const std::string from     = ToLower(keyValues[BBL_JSON_KEY_FROM]);
    const std::string inherits = keyValues[BBL_JSON_KEY_INHERITS];

    if (from == "system" && !keyValues[BBL_JSON_KEY_NAME].empty())
        preset.config = ResolveSystemPreset(preset.type, preset.name);
    else if (!inherits.empty())
        preset.config = ResolveSystemPreset(preset.type, inherits);
    preset.config.apply(fileConfig, true);
    return preset;
}

// #### ADD SETTINGS ####

// Returns "" if it worked, otherwise a sentence saying what is wrong.
std::string ApplySetting(DynamicPrintConfig& config, const std::string& key, const std::string& rawValue) {
    const ConfigOptionDef* def = print_config_def.get(key);
    if (def == nullptr)
        return "unknown setting '" + key + "'. Setting names are OrcaSlicer's JSON names, such as layer_height.";

    std::string value = rawValue;
    const bool isBool    = def->type == coBool || def->type == coBools;
    const bool isPercent = def->type == coPercent || def->type == coPercents;
    const bool isNumber  = isPercent || def->type == coFloat || def->type == coFloats ||
                           def->type == coInt || def->type == coInts;

    if (isBool) {
        const std::string lower = ToLower(value);
        if (lower == "true")  value = "1";
        if (lower == "false") value = "0";
    }
    if (isPercent && !value.empty() && value.back() != '%' && value.find(',') == std::string::npos)
        value += '%';
    if (def->type == coEnum && !def->enum_values.empty() &&
        std::find(def->enum_values.begin(), def->enum_values.end(), value) == def->enum_values.end()) {
        std::string choices;
        for (const std::string& v : def->enum_values) choices += (choices.empty() ? "" : ", ") + v;
        return key + ": '" + rawValue + "' isn't one of " + choices;
    }

    // OrcaSlicer's Bambu presets keep one value per hotend type in array
    // settings (e.g. three nozzle temperatures). A single value is meant for
    // all of them, so repeat it to the array's current length; Print::apply
    // later picks the entry for the actual hotend.
    if (!def->is_scalar()) {
        const char separator = def->type == coStrings ? ';' : ',';
        const ConfigOption* current = config.option(key);
        const size_t count = current != nullptr
            ? static_cast<const ConfigOptionVectorBase*>(current)->size() : 0;
        if (count > 1 && value.find(separator) == std::string::npos) {
            std::string repeated = value;
            for (size_t i = 1; i < count; ++i) repeated += separator + value;
            value = repeated;
        }
    }

    DynamicPrintConfig attempt = config;  // only change `config` if everything checks out
    try {
        attempt.set_deserialize_strict(key, value);
    } catch (const std::exception&) {
        std::string expected = isBool ? "true or false" : isNumber ? "a number" : "text";
        if (!def->is_scalar() && !isBool) expected += " (or a list separated by commas)";
        return key + ": '" + rawValue + "' isn't valid here; expected " + expected;
    }

    if (isNumber) {
        std::string text = attempt.opt_serialize(key);
        std::stringstream items(text);
        std::string item;
        while (std::getline(items, item, ',')) {
            if (!item.empty() && item.back() == '%') item.pop_back();
            double v = 0;
            try { v = std::stod(item); } catch (...) { continue; }  // "nil" and the like
            if (v < def->min || v > def->max) {
                std::string range;
                if (def->min > -FLT_MAX && def->max < FLT_MAX)
                    range = "between " + FormatNumber(def->min) + " and " + FormatNumber(def->max);
                else if (def->min > -FLT_MAX)
                    range = "at least " + FormatNumber(def->min);
                else
                    range = "at most " + FormatNumber(def->max);
                return key + ": " + rawValue + " is out of range; it must be " + range;
            }
        }
    }

    config = std::move(attempt);
    return "";
}

// #### CONFIGURATION ####

// Caller holds g_mutex and has called EnsureInitialized.
DynamicPrintConfig CombinePresets(const DynamicPrintConfig& printerConfig, const std::string& printerName,
                                  const DynamicPrintConfig& printConfig,   const std::string& printName,
                                  const std::vector<LoadedPreset>& filaments) {
    Preset printer(Preset::TYPE_PRINTER, printerName);
    printer.config = printerConfig;
    Preset print(Preset::TYPE_PRINT, printName);
    print.config = printConfig;
    std::vector<Preset> filamentPresets;
    for (const LoadedPreset& f : filaments) {
        filamentPresets.emplace_back(Preset::TYPE_FILAMENT, f.name);
        filamentPresets.back().config = f.config;
    }

    // apply_extruder = false, as the GUI does: Print::apply picks the values
    // for the actual hotend out of the per-hotend arrays itself.
    DynamicPrintConfig full = PresetBundle::construct_full_config(
        printer, print, DynamicPrintConfig(), filamentPresets, false, std::nullopt);

    // What OrcaSlicer's own command line sets before Print::apply.
    const size_t filamentCount = filaments.size();
    const auto* nozzles = full.option<ConfigOptionFloats>("nozzle_diameter");
    const size_t extruderCount = (nozzles != nullptr && !nozzles->values.empty()) ? nozzles->values.size() : 1;
    std::vector<int>& filamentMap = full.option<ConfigOptionInts>("filament_map", true)->values;
    if (extruderCount == 1 || filamentMap.size() < filamentCount)
        filamentMap.assign(filamentCount, 1);
    if (!full.has("nozzle_volume_type"))
        full.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values.resize(extruderCount, nvtStandard);
    return full;
}

// Caller holds g_mutex and has called EnsureInitialized.
const DynamicPrintConfig& DefaultConfig() {
    if (!g_defaultConfig) {
        LoadedPreset filament;
        filament.type   = Preset::TYPE_FILAMENT;
        filament.name   = kDefaultFilament;
        filament.config = DefaultPreset(Preset::TYPE_FILAMENT);
        g_defaultConfig = CombinePresets(DefaultPreset(Preset::TYPE_PRINTER), kDefaultMachine,
                                         DefaultPreset(Preset::TYPE_PRINT), kDefaultProcess, {filament});
    }
    return *g_defaultConfig;
}

// Caller holds g_mutex and has called EnsureInitialized.
DynamicPrintConfig BuildConfig(const std::u16string& settingsList, const std::u16string& filamentList,
                               const std::vector<std::string>& keys, const std::vector<std::string>& values) {
    std::optional<LoadedPreset> printer, print;
    std::vector<LoadedPreset> filaments;

    for (const std::u16string& item : SplitList(settingsList)) {
        LoadedPreset preset = LoadPresetFile(stdfs::absolute(Utf16ToPath(item)));
        if (preset.type == Preset::TYPE_PRINTER) {
            if (printer) throw SliceError("More than one machine settings file was given.");
            printer = std::move(preset);
        } else if (preset.type == Preset::TYPE_PRINT) {
            if (print) throw SliceError("More than one process settings file was given.");
            print = std::move(preset);
        } else {
            filaments.push_back(std::move(preset));
        }
    }
    for (const std::u16string& item : SplitList(filamentList)) {
        LoadedPreset preset = LoadPresetFile(stdfs::absolute(Utf16ToPath(item)));
        if (preset.type != Preset::TYPE_FILAMENT)
            throw SliceError("'" + Utf16ToUtf8(item) + "' was given as a filament, but it is a " +
                             TypeName(preset.type) + " settings file.");
        filaments.push_back(std::move(preset));
    }

    DynamicPrintConfig config;
    if (!printer && !print && filaments.empty()) {
        config = DefaultConfig();
    } else {
        if (filaments.empty()) {
            LoadedPreset filament;
            filament.type   = Preset::TYPE_FILAMENT;
            filament.name   = kDefaultFilament;
            filament.config = DefaultPreset(Preset::TYPE_FILAMENT);
            filaments.push_back(std::move(filament));
        }
        config = CombinePresets(printer ? printer->config : DefaultPreset(Preset::TYPE_PRINTER),
                                printer ? printer->name   : std::string(kDefaultMachine),
                                print   ? print->config   : DefaultPreset(Preset::TYPE_PRINT),
                                print   ? print->name     : std::string(kDefaultProcess),
                                filaments);
    }

    if (keys.size() != values.size())
        throw SliceError("The setting names and values don't match up (" + std::to_string(keys.size()) +
                         " names, " + std::to_string(values.size()) + " values).");
    for (size_t i = 0; i < keys.size(); ++i) {
        const std::string problem = ApplySetting(config, keys[i], values[i]);
        if (!problem.empty()) throw SliceError(problem);
    }
    return config;
}

// #### SLICING ####

// Caller holds g_mutex.
stdfs::path SliceModel(const std::vector<float>& vertices,
                       std::vector<int32_t> indices,
                       const std::u16string& settingsList,
                       const std::u16string& filamentList,
                       const std::u16string& outputFolderText,
                       const std::u16string& gcodeNameText,
                       const std::vector<std::string>& keys,
                       const std::vector<std::string>& values) {
    // ---- Validate the mesh ------------------------------------------------
    if (vertices.empty() || vertices.size() % 3 != 0)
        throw SliceError("The vertex array must hold x, y, z for each vertex (its size must be a "
                         "non-zero multiple of 3); it has " + std::to_string(vertices.size()) +
                         " values.");
    for (size_t i = 0; i < vertices.size(); ++i)
        if (!std::isfinite(vertices[i]))
            throw SliceError("Vertex value " + std::to_string(i) + " is not a finite number.");

    const size_t vertexCount = vertices.size() / 3;
    if (indices.empty()) {
        // No index list: every three vertices form a triangle.
        if (vertexCount % 3 != 0)
            throw SliceError("Without indices, the vertex count must be a multiple of 3; it is " +
                             std::to_string(vertexCount) + ".");
        indices.resize(vertexCount);
        for (size_t i = 0; i < vertexCount; ++i) indices[i] = static_cast<int32_t>(i);
    }
    if (indices.size() % 3 != 0)
        throw SliceError("The index array must hold 3 indices per triangle; it has " +
                         std::to_string(indices.size()) + ".");
    for (size_t i = 0; i < indices.size(); ++i)
        if (indices[i] < 0 || static_cast<size_t>(indices[i]) >= vertexCount)
            throw SliceError("Index " + std::to_string(i) + " is " + std::to_string(indices[i]) +
                             ", but there are only " + std::to_string(vertexCount) + " vertices.");

    // ---- Output folder ----------------------------------------------------
    if (outputFolderText.empty())
        throw SliceError("No output folder was given.");
    std::error_code ec;
    stdfs::path outDir = stdfs::absolute(Utf16ToPath(outputFolderText), ec);
    if (ec) throw SliceError("Bad output folder path: " + Utf16ToUtf8(outputFolderText));
    stdfs::create_directories(outDir, ec);
    if (!IsDir(outDir))
        throw SliceError("Could not create the output folder " + Show(outDir));
    outDir = stdfs::weakly_canonical(outDir, ec);
    // "cute_fox.stl", "cute_fox" or "models/cute_fox.stl" -> "cute_fox.gcode"
    stdfs::path gcodeName = Utf16ToPath(gcodeNameText).filename();
    const std::string modelExtension = ToLower(Show(gcodeName.extension()));
    for (const char* known : {".stl", ".obj", ".3mf", ".step", ".stp", ".amf", ".gcode"})
        if (modelExtension == known) { gcodeName.replace_extension(); break; }
    if (gcodeName.empty() || gcodeName == "." || gcodeName == "..")
        gcodeName = kDefaultGcodeName;
    gcodeName += ".gcode";
    const stdfs::path gcodeFile = outDir / gcodeName;
    stdfs::remove(gcodeFile, ec);  // never hand back G-code left over from an earlier run

    // ---- Settings -----------------------------------------------------------
    EnsureInitialized();
    DynamicPrintConfig config = BuildConfig(settingsList, filamentList, keys, values);

    // ---- Mesh -> Model ------------------------------------------------------
    std::vector<Vec3f> points(vertexCount);
    for (size_t i = 0; i < vertexCount; ++i) {
        const float x = vertices[3 * i], y = vertices[3 * i + 1], z = vertices[3 * i + 2];
        points[i] = kConvertYUpToZUp ? Vec3f(x, -z, y) : Vec3f(x, y, z);
    }
    std::vector<Vec3i32> faces;
    faces.reserve(indices.size() / 3);
    for (size_t t = 0; t + 2 < indices.size(); t += 3) {
        const int32_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
        if (a != b && b != c && a != c) faces.emplace_back(a, b, c);  // drop degenerate triangles
    }
    if (faces.empty())
        throw SliceError("The mesh has no usable triangles (every triangle repeats a vertex).");

    Model model;
    ModelObject* object = model.add_object();
    object->name = "QuorumModel";
    object->add_volume(TriangleMesh(points, faces));
    ModelInstance* instance = object->add_instance();
    object->center_around_origin();

    // Middle of the bed, lowest point on the bed (what --arrange and
    // --ensure-on-bed did for a single model).
    Vec2d bedCenter(0.0, 0.0);
    if (const auto* area = config.option<ConfigOptionPoints>("printable_area"); area != nullptr && !area->values.empty())
        bedCenter = BoundingBoxf(area->values).center();
    instance->set_offset(Vec3d(bedCenter.x(), bedCenter.y(), 0.0));
    object->ensure_on_bed();

    // ---- Slice --------------------------------------------------------------
    Print print;
    print.set_status_silent();
    print.apply(model, config);

    // OrcaSlicer checks the printer model the same way before validating.
    const std::string& printerModel = config.opt_string("printer_model", true);
    print.is_BBL_printer() = printerModel.compare(0, 9, "Bambu Lab") == 0;

    std::vector<StringObjectException> warnings;
    const StringObjectException error = print.validate(&warnings);
    if (!error.string.empty())
        throw SliceError("These settings can't print this model: " + error.string);

    print.process();

    GCodeProcessorResult result;
    const std::string written = print.export_gcode(Show(gcodeFile), &result, nullptr);
    const stdfs::path writtenPath = written.empty() ? gcodeFile : Utf8ToPath(written);
    if (!IsFile(writtenPath))
        throw SliceError("Slicing finished, but no G-code was written to " + Show(writtenPath));
    return writtenPath;
}

}  // namespace

// #### JNI ####
extern "C" {

JNIEXPORT jstring JNICALL
Java_plugins_quorum_Libraries_Game_Graphics_Models_Printing_Slicer_SliceOrca(
        JNIEnv* env, jclass /*cls*/,
        jfloatArray jvertices, jintArray jindices,
        jstring jsettings, jstring jfilament, jstring joutputFolder,
        jstring jgcodeName, jobjectArray jkeys, jobjectArray jvalues) {
    try {
        if (jvertices == nullptr)
            throw SliceError("The vertex array is undefined.");

        std::vector<float> vertices(static_cast<size_t>(env->GetArrayLength(jvertices)));
        if (!vertices.empty())
            env->GetFloatArrayRegion(jvertices, 0, static_cast<jsize>(vertices.size()), vertices.data());

        std::vector<int32_t> indices;
        if (jindices != nullptr) {
            indices.resize(static_cast<size_t>(env->GetArrayLength(jindices)));
            if (!indices.empty())
                env->GetIntArrayRegion(jindices, 0, static_cast<jsize>(indices.size()),
                                       reinterpret_cast<jint*>(indices.data()));
        }
        if (env->ExceptionCheck()) return nullptr;

        const std::u16string settings = JavaToUtf16(env, jsettings);
        const std::u16string filament = JavaToUtf16(env, jfilament);
        const std::u16string output   = JavaToUtf16(env, joutputFolder);
        const std::u16string name     = JavaToUtf16(env, jgcodeName);
        const std::vector<std::string> keys   = JavaToStrings(env, jkeys, "setting names");
        const std::vector<std::string> values = JavaToStrings(env, jvalues, "setting values");

        std::lock_guard<std::mutex> lock(g_mutex);
        const stdfs::path gcode = SliceModel(vertices, std::move(indices), settings, filament, output, name, keys, values);
        return NewJavaString(env, PathToUtf16(gcode));
    } catch (const SliceError& e) {
        ThrowJava(env, "java/lang/RuntimeException", e.what());
    } catch (const stdfs::filesystem_error& e) {
        ThrowJava(env, "java/lang/RuntimeException", std::string("File error while slicing: ") + e.what());
    } catch (const std::bad_alloc&) {
        ThrowJava(env, "java/lang/OutOfMemoryError", "Out of memory while slicing the model.");
    } catch (const std::exception& e) {
        ThrowJava(env, "java/lang/RuntimeException", std::string("Slicing failed: ") + e.what());
    } catch (...) {
        ThrowJava(env, "java/lang/RuntimeException", "Slicing failed with an unknown error.");
    }
    return nullptr;
}

// Returns "" if key = value is a valid setting, otherwise what is wrong.
// Only needs libslic3r's setting definitions, not the resources folder.
JNIEXPORT jstring JNICALL
Java_plugins_quorum_Libraries_Game_Graphics_Models_Printing_Slicer_checkSetting(
        JNIEnv* env, jclass /*cls*/, jstring jkey, jstring jvalue) {
    try {
        if (jkey == nullptr) return NewJavaString(env, std::string("The setting name is undefined."));
        if (jvalue == nullptr) return NewJavaString(env, std::string("The setting value is undefined."));
        DynamicPrintConfig scratch;
        const std::string problem = ApplySetting(scratch, JavaToUtf8(env, jkey), JavaToUtf8(env, jvalue));
        return NewJavaString(env, problem);
    } catch (const std::exception& e) {
        ThrowJava(env, "java/lang/RuntimeException", std::string("Could not check the setting: ") + e.what());
    } catch (...) {
        ThrowJava(env, "java/lang/RuntimeException", "Could not check the setting.");
    }
    return nullptr;
}

// The value a setting has in the default presets, as OrcaSlicer's JSON writes it.
JNIEXPORT jstring JNICALL
Java_plugins_quorum_Libraries_Game_Graphics_Models_Printing_Slicer_getDefault(
        JNIEnv* env, jclass /*cls*/, jstring jkey) {
    try {
        const std::string key = JavaToUtf8(env, jkey);
        if (print_config_def.get(key) == nullptr)
            throw SliceError("unknown setting '" + key + "'");
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureInitialized();
        const DynamicPrintConfig& defaults = DefaultConfig();
        if (defaults.has(key))
            return NewJavaString(env, defaults.opt_serialize(key));
        // Not in the presets: libslic3r's own default.
        const ConfigOption* fallback = print_config_def.get(key)->default_value.get();
        return NewJavaString(env, fallback != nullptr ? fallback->serialize() : std::string());
    } catch (const std::exception& e) {
        ThrowJava(env, "java/lang/RuntimeException", e.what());
    } catch (...) {
        ThrowJava(env, "java/lang/RuntimeException", "Could not read the setting.");
    }
    return nullptr;
}

}  // extern "C"
