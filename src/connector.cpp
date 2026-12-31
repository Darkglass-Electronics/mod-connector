// SPDX-FileCopyrightText: 2024-2026 Filipe Coelho <falktx@darkglass.com>
// SPDX-License-Identifier: ISC

#define MOD_LOG_GROUP "connector"

#include "connector.hpp"
#include "json.hpp"
#include "utils.hpp"

#include "kxstudio-lv2-extensions/kx-properties.lv2/props.h"

#include <cstddef>
#include <cstring>
#include <fstream>

#ifdef _WIN32
#include <shlobj.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

#ifdef __linux__
#include <fcntl.h>
#endif

#define JSON_PRESET_VERSION_CURRENT 1
#define JSON_PRESET_VERSION_MIN_SUPPORTED 1
#define JSON_PRESET_VERSION_MAX_SUPPORTED 1

#ifdef BINDING_ACTUATOR_IDS
static constexpr const char* kBindingActuatorIDs[NUM_BINDING_ACTUATORS] = { BINDING_ACTUATOR_IDS };
#endif

#ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
static constexpr const bool kBindingActuatorParamChangesNotSaved[NUM_BINDING_ACTUATORS] = { BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED };
#endif

using ParameterBindingIterator = std::list<HostParameterBinding>::iterator;
using ParameterBindingIteratorConst = std::list<HostParameterBinding>::const_iterator;

// --------------------------------------------------------------------------------------------------------------------

static constexpr const uint32_t Lv2ParameterNotAllowedToChange
    = Lv2PortIsOutput|Lv2ParameterVirtual;

static constexpr const uint32_t Lv2ParameterNotAllowedInBindings
    = Lv2PortIsOutput|Lv2ParameterMayUpdateBlockedState;

static constexpr const uint32_t Lv2ParameterNotAllowedInQuickPot
    = Lv2PortIsOutput|Lv2ParameterHidden|Lv2ParameterNotInQuickPot|Lv2ParameterMayUpdateBlockedState;

static constexpr const uint32_t Lv2ParameterNotAllowedInScenes
    = Lv2PortIsOutput|Lv2ParameterVirtual|Lv2ParameterExpensive|Lv2ParameterMayUpdateBlockedState|Lv2ParameterChangesNotSavedToPreset;

// --------------------------------------------------------------------------------------------------------------------

static constexpr const uint32_t Lv2PropertyNotAllowedToChange = Lv2PropertyIsReadOnly;

// --------------------------------------------------------------------------------------------------------------------

static std::string getDefaultPluginBundleForBlock(const HostBlock& blockdata)
{
  #if defined(_WIN32)
    WCHAR wpath[MAX_PATH] = {};
    if (SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, wpath) == S_OK)
        return format("%ls\\LV2\\default-%s%s.lv2",
                      wpath,
                      blockdata.meta.brand.c_str(),
                      blockdata.meta.abbreviation.c_str());
    return {};
  #else
    return format(
   #ifdef __APPLE__
        "%s/Library/Audio/Plug-Ins/LV2/default-%s%s.lv2",
   #else
        "%s/.lv2/default-%s%s.lv2",
   #endif
        homedir().c_str(),
        blockdata.meta.brand.c_str(),
        blockdata.meta.abbreviation.c_str()
    );
  #endif
}

static std::string getNextMacroBindingName(const HostConnector::Current& current)
{
    std::string test;

    for (uint8_t i = 0; i < NUM_BINDING_ACTUATORS; ++i)
    {
        test = format("Macro %d", i + 1);

        bool usable = true;
        for (uint8_t j = 0; j < NUM_BINDING_ACTUATORS; ++j)
        {
            if (current.bindings[j].name == test)
            {
                usable = false;
                break;
            }
        }

        if (usable)
            return test;
    }

    return "Macro";
}

// --------------------------------------------------------------------------------------------------------------------

static std::array<unsigned char, UUID_SIZE> generateUUID()
{
    std::array<unsigned char, UUID_SIZE> uuid;

   #ifdef __linux__
    bool devok = false;

    if (const int fd = open("/dev/random", O_NONBLOCK); fd > 0)
    {
        if (read(fd, uuid.data(), UUID_SIZE) == UUID_SIZE)
            devok = true;

        close(fd);
    }

    if (! devok)
   #endif
    {
        for (int i = 0; i < UUID_SIZE / 2; ++i)
            *reinterpret_cast<uint16_t*>(uuid.data() + i * 2) = rand();
    }

    // make it standards compliant
    uuid[6] = 0x40 | (uuid[6] & 0x0f);
    uuid[8] = 0x80 | (uuid[8] & 0x3f);

    return uuid;
}

static std::array<unsigned char, UUID_SIZE> str2uuid(const std::string& uuidstr)
{
    assert_return(uuidstr.length() == UUID_SIZE * 2 + 3, generateUUID());

    std::array<unsigned char, UUID_SIZE> uuid;
    unsigned char* const uuidptr = uuid.data();

    if (std::sscanf(uuidstr.c_str(),
                    "%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx-",
                    uuidptr,
                    uuidptr + 1,
                    uuidptr + 2,
                    uuidptr + 3,
                    uuidptr + 4,
                    uuidptr + 5,
                    uuidptr + 6,
                    uuidptr + 7) != 8)
    {
        mod_log_warn("failed to read uuid1: %s", uuidstr.c_str());
        return generateUUID();
    }

    if (std::sscanf(uuidstr.c_str() + (8 * 2 + 1),
                    "%02hhx%02hhx%02hhx%02hhx-%02hhx%02hhx%02hhx%02hhx-",
                    uuidptr + 8,
                    uuidptr + 9,
                    uuidptr + 10,
                    uuidptr + 11,
                    uuidptr + 12,
                    uuidptr + 13,
                    uuidptr + 14,
                    uuidptr + 15) != 8)
    {
        mod_log_warn("failed to read uuid2: %s", uuidstr.c_str() + (8 * 2 + 1));
        return generateUUID();
    }

    if (std::sscanf(uuidstr.c_str() + (16 * 2 + 3),
                    "%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx",
                    uuidptr + 16,
                    uuidptr + 17,
                    uuidptr + 18,
                    uuidptr + 19,
                    uuidptr + 20,
                    uuidptr + 21,
                    uuidptr + 22,
                    uuidptr + 23,
                    uuidptr + 24,
                    uuidptr + 25,
                    uuidptr + 26,
                    uuidptr + 27) != 12)
    {
        mod_log_warn("failed to read uuid3: %s", uuidstr.c_str() + (16 * 2 + 3));
        return generateUUID();
    }

    return uuid;
}

static std::string uuid2str(const std::array<unsigned char, UUID_SIZE>& uuid)
{
    return format("%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx-",
                  uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6], uuid[7])
        + format("%02hhx%02hhx%02hhx%02hhx-", uuid[8], uuid[9], uuid[10], uuid[11])
        + format("%02hhx%02hhx%02hhx%02hhx-", uuid[12], uuid[13], uuid[14], uuid[15])
        + format("%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx%02hhx",
                 uuid[16], uuid[17], uuid[18], uuid[19], uuid[20], uuid[21],
                 uuid[22], uuid[23], uuid[24], uuid[25], uuid[26], uuid[27]);
}

// --------------------------------------------------------------------------------------------------------------------

static void swapFiles(const std::string& fileA, const std::string& fileB)
{
    if (std::filesystem::exists(fileA) && std::filesystem::exists(fileB))
    {
        // both files exist, we need to rename one to a temporary location so we can safely swap them
        const std::string tmp = fileA + ".tmp";
        std::filesystem::rename(fileA, tmp);
        std::filesystem::rename(fileB, fileA);
        std::filesystem::rename(tmp, fileB);
    }
    else if (std::filesystem::exists(fileA))
    {
        // only file A exists, do a simple rename
        std::filesystem::rename(fileA, fileB);
    }
    else if (std::filesystem::exists(fileB))
    {
        // only file B exists, do a simple rename
        std::filesystem::rename(fileB, fileA);
    }
}

// --------------------------------------------------------------------------------------------------------------------

static void resetParameter(HostConnector::Parameter& paramdata)
{
    paramdata = {};
    paramdata.meta.hwbinding = UINT8_MAX;
    paramdata.meta.max = 1.f;
    paramdata.scenes.values.fill(0.f);
    paramdata.scenes.lastSavedValues.fill(0.f);
}

static void resetProperty(HostConnector::Property& propdata)
{
    propdata = {};
}

// --------------------------------------------------------------------------------------------------------------------

static bool isNullBlock(const HostConnector::Block& blockdata)
{
    return isNullURI(blockdata.uri);
}

static bool isNullBlock(const HostConnector::BlockData& blockdata)
{
    return isNullURI(blockdata.uri);
}

// --------------------------------------------------------------------------------------------------------------------

static constexpr const char* SceneMode2Str(const HostSceneMode sceneMode)
{
    switch (sceneMode)
    {
    case HostConnector::kSceneModeActivate:
        return "kSceneModeActivate";
    case HostConnector::kSceneModeClear:
        return "kSceneModeClear";
    case HostConnector::kSceneModeUpdate:
        return "kSceneModeUpdate";
    case HostConnector::kSceneModeActivateTemporarily:
        return "kSceneModeActivateTemporarily";
    case HostConnector::kSceneModeClearTemporarily:
        return "kSceneModeClearTemporarily";
    case HostConnector::kSceneModeUpdateTemporarily:
        return "kSceneModeUpdateTemporarily";
    }

    return "";
}

// --------------------------------------------------------------------------------------------------------------------

template <typename T>
static inline constexpr T normalized(T value, T min, T max)
{
    return value <= min ? static_cast<T>(0)
        : value >= max ? static_cast<T>(1)
        : (value - min) / (max - min);
}

template <typename T>
static inline constexpr T unnormalized(T value, T min, T max)
{
    return value <= static_cast<T>(0) ? min
        : value >= static_cast<T>(1) ? max
        : min + value * (max - min);
}

template <class Meta, typename T>
static inline constexpr T normalized(const Meta& meta, T value)
{
    return normalized<T>(value, meta.min, meta.max);
}

template <class Meta, typename T>
static inline constexpr T unnormalized(const Meta& meta, T value)
{
    return unnormalized<T>(value, meta.min, meta.max);
}

static inline constexpr bool shouldSaveParameterToPreset(const uint32_t flags)
{
    if ((flags & (Lv2ParameterNotAllowedToChange|Lv2ParameterChangesNotSavedToPreset)) != 0)
        return false;
    if ((flags & (Lv2ParameterHidden|Lv2ParameterSavedToPreset)) == Lv2ParameterHidden)
        return false;
    return true;
}

static inline constexpr bool shouldSavePropertyToPreset(const uint32_t flags)
{
    if ((flags & (Lv2PropertyNotAllowedToChange|Lv2ParameterChangesNotSavedToPreset)) != 0)
        return false;
    if ((flags & (Lv2ParameterHidden|Lv2ParameterSavedToPreset)) == Lv2ParameterHidden)
        return false;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

static constexpr uint16_t instanceIdFromInt(const int id) noexcept
{
    return id >= 0 ? id : kMaxHostInstances;
}

static constexpr int instanceIdToInt(const uint16_t id) noexcept
{
    return id != kMaxHostInstances ? id : -1;
}

// --------------------------------------------------------------------------------------------------------------------

static bool loadPresetRootFromFile(const char* const filename, nlohmann::json& j)
{
    std::ifstream f(filename);
    if (f.fail())
        return false;

    try {
        j = nlohmann::json::parse(f);
    } catch (...) {
        return false;
    }

    if (! j.contains("preset"))
    {
        mod_log_warn("failed to load \"%s\": missing required fields 'preset'", filename);
        return false;
    }

    if (! j.contains("type"))
    {
        mod_log_warn("failed to load \"%s\": missing required field 'type'", filename);
        return false;
    }

    if (! j.contains("version"))
    {
        mod_log_warn("failed to load \"%s\": missing required field 'version'", filename);
        return false;
    }

    try {
        if (j["type"].get<std::string>() != "preset")
        {
            mod_log_warn("loadPresetFromFile(\"%s\"): failed, file is not preset type", filename);
            return false;
        }

        const int version = j["version"].get<int>();
        if (version < JSON_PRESET_VERSION_MIN_SUPPORTED || version > JSON_PRESET_VERSION_MAX_SUPPORTED)
        {
            mod_log_warn("loadPresetFromFile(\"%s\"): failed, version mismatch", filename);
            return false;
        }

    } catch (const std::exception& e) {
        mod_log_warn("failed to parse \"%s\": %s", filename, e.what());
        return false;
    } catch (...) {
        mod_log_warn("failed to parse \"%s\": unknown exception", filename);
        return false;
    }

    return true;
}


static bool loadPresetFromFile(const char* const filename, nlohmann::json& j)
{
    if (! loadPresetRootFromFile(filename, j))
        return false;

    try {
        j = j["preset"].get<nlohmann::json>();
    } catch (const std::exception& e) {
        mod_log_warn("failed to parse \"%s\": %s", filename, e.what());
        return false;
    } catch (...) {
        mod_log_warn("failed to parse \"%s\": unknown exception", filename);
        return false;
    }

    return true;
}

static bool safeJsonSave(const nlohmann::json& json, const std::string& filename)
{
    if (FILE* const fd = std::fopen((filename + ".tmp").c_str(), "w"))
    {
        const std::string jsonstr = json.dump(2, ' ', false, nlohmann::detail::error_handler_t::replace);

        std::fwrite(jsonstr.c_str(), 1, jsonstr.length(), fd);
        std::fflush(fd);
       #ifndef _WIN32
        fsync(fileno(fd));
        // syncfs(fileno(fd));
       #endif
        std::fclose(fd);
        std::rename((filename + ".tmp").c_str(), filename.c_str());
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::Bindings::copy(const Bindings& other)
{
    name = other.name;
    value = other.value;

    parameters.clear();
    for (const ParameterBinding& item : other.parameters)
        parameters.push_back(item);
}

void HostConnector::Preset::copy(const Preset& other)
{
    scene = other.scene;
    name = other.name;
    filename = other.filename;
    for (uint8_t i = 0; i < NUM_BINDING_ACTUATORS; ++i)
        bindings[i].copy(other.bindings[i]);
    background = other.background;
    metadata = other.metadata;
    scenes = other.scenes;
    uuid = other.uuid;
    chains = other.chains;
}

// constructor definition in C++ file because we dont want the big `json.hpp` in public headers
HostConnector::Preset::~Preset()
{
}

// --------------------------------------------------------------------------------------------------------------------

HostConnector::HostConnector(Callback* const callback, IPC* const ipc)
    : _host(this, ipc),
      _callback(callback)
{
    for (uint8_t p = 0; p < NUM_PRESETS_PER_BANK; ++p)
    {
        resetPreset(_presets[p]);
        resetPresetPorts(_presets[p]);
    }

    resetPreset(_current);
    resetPresetPorts(_current);

    ok = _host.last_error.empty();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setCallback(Callback* const callback)
{
    _callback = callback;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::disconnect()
{
    ok = false;
    _host.close();
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::reconnect()
{
    ok = _host.reconnect();
    return ok;
}

// --------------------------------------------------------------------------------------------------------------------

const std::string& HostConnector::getLastError() const
{
    return _host.last_error;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::monitorBlocksCPULoad(const bool enable)
{
    if (_current.numLoadedPlugins == 0)
        return;

    std::vector<int16_t> instances;
    instances.reserve(NUM_BLOCK_CHAIN_ROWS * NUM_BLOCKS_PER_PRESET);

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            if (isNullBlock(_current.chains[row].blocks[bl]))
                continue;

            if (const HostBlockPair hbp = _mapper.get(_current.preset, row, bl); hbp.id != kMaxHostInstances)
                instances.push_back(hbp.id);
        }
    }

    if (! instances.empty())
        _host.monitor_cpu_load(enable, instances.size(), instances.data());
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::monitorMidiControl(const uint8_t midiChannel, const bool enable)
{
    return _host.monitor_midi_control(midiChannel, enable);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::monitorMidiProgram(const uint8_t midiChannel, const bool enable)
{
    return _host.monitor_midi_program(midiChannel, enable);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::midiOut(const uint8_t size, const uint8_t* const data)
{
    return _host.midi_out(size, data);
}


// --------------------------------------------------------------------------------------------------------------------

std::string HostConnector::getBlockId(const uint8_t row, const uint8_t block) const
{
    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);

    if (hbp.id == kMaxHostInstances)
        return {};

    if (hbp.pair == kMaxHostInstances)
        return format(MOD_HOST_EFFECT_PREFIX "%u", hbp.id);

    return format(MOD_HOST_EFFECT_PREFIX "%u + " MOD_HOST_EFFECT_PREFIX "%u", hbp.id, hbp.pair);
}

std::string HostConnector::getBlockIdNoPair(const uint8_t row, const uint8_t block) const
{
    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);

    if (hbp.id == kMaxHostInstances)
        return {};

    return format(MOD_HOST_EFFECT_PREFIX "%u", hbp.id);
}

std::string HostConnector::getBlockIdPairOnly(const uint8_t row, const uint8_t block) const
{
    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);

    if (hbp.pair == kMaxHostInstances)
        return {};

    return format(MOD_HOST_EFFECT_PREFIX "%u", hbp.pair);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::printStateForDebug(const bool withBlocks, const bool withParams, const bool withBindings) const
{
    if (_mod_log_level() < 3)
        return;

    fprintf(stderr, "------------------------------------------------------------------\n");
    fprintf(stderr, "Dumping current state:\n");
    fprintf(stderr, "\tPreset: %u\n", _current.preset);
    fprintf(stderr, "\tScene: %u\n", _current.scene);
    fprintf(stderr, "\tNum loaded plugins: %u\n", _current.numLoadedPlugins);
    fprintf(stderr, "\tDirty: %s\n", bool2str(_current.dirty));
    fprintf(stderr, "\tFilename: %s\n", _current.filename.c_str());
    fprintf(stderr, "\tName: %s\n", _current.name.c_str());

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS && (withBlocks || withParams); ++row)
    {
       #if NUM_BLOCK_CHAIN_ROWS != 1
        fprintf(stderr, "\n\t--- Row %u\n", row);
       #endif

        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET && (withBlocks || withParams); ++bl)
        {
            const Block& blockdata(_current.chains[row].blocks[bl]);

            if (isNullBlock(blockdata))
            {
                fprintf(stderr, "\n\tBlock %u: (empty)\n", bl);
                continue;
            }

            fprintf(stderr, "\n\tBlock %u: %s | %s\n", bl, blockdata.uri.c_str(), blockdata.meta.name.c_str());

            if (withBlocks)
            {
                fprintf(stderr, "\t\tQuick Pot: '%s' | %u\n", blockdata.quickpotSymbol.c_str(), blockdata.meta.quickpotIndex);
                fprintf(stderr, "\t\tnumParametersInScenes: %u\n", blockdata.meta.numParametersInScenes);
                fprintf(stderr, "\t\tnumInputs: %u\n", blockdata.meta.numInputs);
                fprintf(stderr, "\t\tnumOutputs: %u\n", blockdata.meta.numOutputs);
                fprintf(stderr, "\t\tnumSideInputs: %u\n", blockdata.meta.numSideInputs);
                fprintf(stderr, "\t\tnumSideOutputs: %u\n", blockdata.meta.numSideOutputs);
            }

            for (uint8_t p = 0, size = blockdata.parameters.size(); p < size && withParams; ++p)
            {
                const Parameter& paramdata(blockdata.parameters[p]);

                fprintf(stderr, "\t\tParameter %u: '%s' | '%s'\n",
                        p, paramdata.symbol.c_str(), paramdata.meta.name.c_str());
                fprintf(stderr, "\t\t\tFlags: %x\n", paramdata.meta.flags);
                if (paramdata.meta.hwbinding != UINT8_MAX)
                {
                   #ifdef BINDING_ACTUATOR_IDS
                    fprintf(stderr, "\t\t\tHwBinding: %s\n", kBindingActuatorIDs[paramdata.meta.hwbinding]);
                   #else
                    fprintf(stderr, "\t\t\tHwBinding: %d\n", paramdata.meta.hwbinding);
                   #endif
                }
                else
                {
                    fprintf(stderr, "\t\t\tHwBinding: (none)\n");
                }
                fprintf(stderr, "\t\t\tDefault: %f\n", paramdata.meta.def);
                fprintf(stderr, "\t\t\tMinimum: %f\n", paramdata.meta.min);
                fprintf(stderr, "\t\t\tMaximum: %f\n", paramdata.meta.max);
                fprintf(stderr, "\t\t\tUnit: %s\n", paramdata.meta.unit.c_str());
            }

            for (uint8_t p = 0, size = blockdata.properties.size(); p < size && withParams; ++p)
            {
                const Property& propdata(blockdata.properties[p]);

                fprintf(stderr, "\t\tProperty %u: '%s' | '%s'\n",
                        p, propdata.uri.c_str(), propdata.meta.name.c_str());
                fprintf(stderr, "\t\t\tFlags: %x\n", propdata.meta.flags);
            }
        }
    }

    for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS && withBindings; ++hwid)
    {
       #ifdef BINDING_ACTUATOR_IDS
        const std::string hwname = kBindingActuatorIDs[hwid];
       #else
        const std::string hwname = std::to_string(hwid + 1);
       #endif
        fprintf(stderr, "\n\tBindings for '%s', value: %f:\n", hwname.c_str(), _current.bindings[hwid].value);

        if (_current.bindings[hwid].parameters.empty())
        {
            fprintf(stderr, "\t\t(empty)\n");
            continue;
        }

        for (const ParameterBinding& bindingdata : _current.bindings[hwid].parameters)
        {
            fprintf(stderr, "\t\t- Block %u, Parameter %u/'%s', min: %f, max: %f\n",
                    bindingdata.block,
                    bindingdata.meta.parameterIndex,
                    bindingdata.parameterSymbol.c_str(),
                    bindingdata.min,
                    bindingdata.max);
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

const HostConnector::Preset& HostConnector::getBankPreset(const uint8_t preset) const
{
    assert(preset < NUM_PRESETS_PER_BANK);

    return _presets[preset];
}

// --------------------------------------------------------------------------------------------------------------------

const HostConnector::Preset& HostConnector::getCurrentPreset(const uint8_t preset) const
{
    assert(preset < NUM_PRESETS_PER_BANK);

    return _current.preset != preset ? _presets[preset] : _current;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::canAddSidechainInput(const uint8_t row, const uint8_t block) const
{
    assert_return(row == 0, false);
    assert(block < NUM_BLOCKS_PER_PRESET);

    if (_current.numLoadedPlugins == 0)
        return false;

    // cannot add input/playback/sink on first block
    if (block == 0)
        return false;

    const ChainRow& chaindata(_current.chains[0]);

    // must have a matching sidechain output/capture/source before
    bool hasMatchingSource = false;
    for (uint8_t bl = block - 1; bl != UINT8_MAX; --bl)
    {
        const Block& blockdata(chaindata.blocks[bl]);
        if (isNullBlock(blockdata))
            continue;
        if (blockdata.meta.numSideInputs != 0)
            return false;
        if (blockdata.meta.numSideOutputs != 0)
        {
            hasMatchingSource = true;
            break;
        }
    }

    if (!hasMatchingSource)
        return false;

    // must NOT have sidechain input after
    for (uint8_t bl = block + 1; bl < NUM_BLOCKS_PER_PRESET; ++bl)
    {
        const Block& blockdata(chaindata.blocks[bl]);
        if (isNullBlock(blockdata))
            continue;
        if (blockdata.meta.numSideInputs != 0)
            return false;
    }

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::canAddSidechainOutput(const uint8_t row, const uint8_t block) const
{
    assert_return(row == 0, false);
    assert(block < NUM_BLOCKS_PER_PRESET);

    if (_current.numLoadedPlugins == 0)
        return true;

    const ChainRow& chaindata(_current.chains[0]);

    // TODO limit amount of next chains, check for enough space, etc

    for (const Block& blockdata : chaindata.blocks)
    {
        if (isNullBlock(blockdata))
            continue;

        // TODO for now we only allow 1 sidechain output, because WIP development
        if (blockdata.meta.numSideOutputs != 0)
            return false;
    }

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::setJackPorts(const std::array<std::string, 2>& capture, const std::array<std::string, 2>& playback)
{
    ChainRow& chaindata(_current.chains[0]);

    if (chaindata.capture[0] == capture[0] && chaindata.capture[1] == capture[1] &&
        chaindata.playback[0] == playback[0] && chaindata.playback[1] == playback[1])
        return false;

    // nothing special to do if first preset has not been loaded yet
    if (_firstboot)
    {
        chaindata.capture = capture;
        chaindata.playback = playback;
        for (Preset& presetdata : _presets)
        {
            presetdata.chains[0].capture = capture;
            presetdata.chains[0].playback = playback;
        }
        return true;
    }

    // first first and last blocks
    uint8_t firstBlock = UINT8_MAX;
    uint8_t lastBlock = UINT8_MAX;

    // disconnect old chain endpoints
    if (_current.numLoadedPlugins == 0)
    {
        hostDisconnectChainEndpoints(0);
    }
    else
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            if (!isNullBlock(chaindata.blocks[bl]))
            {
                if (firstBlock == UINT8_MAX)
                    firstBlock = bl;

                lastBlock = bl;
            }
        }

        assert(firstBlock != UINT8_MAX);
        assert(lastBlock != UINT8_MAX);

        hostDisconnectAllBlockInputs(0, firstBlock);
        hostDisconnectAllBlockOutputs(0, lastBlock);
    }

#if MONITOR_AUDIO_LEVELS
    // unmonitor old ports
    if constexprstr (std::strcmp(JACK_PLAYBACK_MONITOR_PORT_1, JACK_PLAYBACK_MONITOR_PORT_2) != 0)
        _host.monitor_audio_levels(JACK_PLAYBACK_MONITOR_PORT_2, false);

    _host.monitor_audio_levels(JACK_PLAYBACK_MONITOR_PORT_1, false);

    if (chaindata.capture[0] != chaindata.capture[1])
        _host.monitor_audio_levels(chaindata.capture[1].c_str(), false);

    _host.monitor_audio_levels(chaindata.capture[0].c_str(), false);
#endif

    // set new ports
    chaindata.capture = capture;
    chaindata.playback = playback;
    for (Preset& presetdata : _presets)
    {
        presetdata.chains[0].capture = capture;
        presetdata.chains[0].playback = playback;
    }

    // reconnect endpoints again
    if (_current.numLoadedPlugins == 0)
    {
        hostConnectChainEndpoints(0);
    }
    else
    {
        hostConnectBlockToChainInput(0, firstBlock);
        hostConnectBlockToChainOutput(0, lastBlock);
    }

#if MONITOR_AUDIO_LEVELS
    // monitor new ports
    _host.monitor_audio_levels(capture[0].c_str(), true);

    if (capture[0] != capture[1])
        _host.monitor_audio_levels(capture[1].c_str(), true);

    _host.monitor_audio_levels(JACK_PLAYBACK_MONITOR_PORT_1, true);

    if constexprstr (std::strcmp(JACK_PLAYBACK_MONITOR_PORT_1, JACK_PLAYBACK_MONITOR_PORT_2) != 0)
        _host.monitor_audio_levels(JACK_PLAYBACK_MONITOR_PORT_2, true);       
#endif

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::loadBankFromPresetFiles(const std::array<std::string, NUM_PRESETS_PER_BANK>& filenames,
                                            const uint8_t initialPresetToLoad,
                                            const bool discardMetadata,
                                            const bool loadNow)
{
    assert(initialPresetToLoad < NUM_PRESETS_PER_BANK);
    mod_log_debug("loadBankFromPresetFiles(..., %u, %s. %s)",
                  initialPresetToLoad, bool2str(discardMetadata), bool2str(loadNow));

    for (uint8_t pr = 0; pr < NUM_PRESETS_PER_BANK; ++pr)
    {
        Preset& presetdata = _presets[pr];

        nlohmann::json j;
        if (loadPresetFromFile(filenames[pr].c_str(), j))
            jsonPresetLoad(presetdata, j, discardMetadata);
        else
            resetPreset(presetdata);

        presetdata.filename = filenames[pr];
    }

    // create current preset data from selected initial preset
    static_cast<Preset&>(_current).copy(_presets[initialPresetToLoad]);
    _current.preset = initialPresetToLoad;
    _current.defaultScene = _current.scene;

    if (loadNow)
    {
        const Host::NonBlockingScope hnbs(_host);
        hostClearAndLoadCurrentBank();
    }
}

// --------------------------------------------------------------------------------------------------------------------

std::string HostConnector::getPresetNameFromFile(const char* const filename)
{
    mod_log_debug("getPresetNameFromFile(\"%s\")", filename);

    nlohmann::json j;
    if (! loadPresetFromFile(filename, j))
        return {};

    try {
        return j["name"].get<std::string>();
    } catch (...) {}

    return {};
}

std::optional<nlohmann::json> HostConnector::getPresetMetadataFromFile(const char* const filename, const std::string& key)
{
    mod_log_debug("getPresetMetadataFromFile(\"%s\", \"%s\")", filename, key.c_str());
    nlohmann::json j;
    if (! loadPresetFromFile(filename, j))
        return {};

    try {
        if (! j.contains("metadata"))
            return {};
        j = j["metadata"];
        if (! j.is_object())
            return {};
        if (key.empty())
            return j;
        if (! j.contains(key))
            return {};
        return j[key];
    } catch(...) {}

    return {};
}

bool HostConnector::updatePresetMetadataInFile(const char* const filename, const std::string& key, const nlohmann::json& value)
{
    mod_log_debug("updatePresetMetadataInFile(\"%s\", \"%s\", ...)", filename, key.c_str());
    assert(filename != nullptr);
    assert(! key.empty());

    nlohmann::json root;
    if (! loadPresetRootFromFile(filename, root))
        return false;
    if (! (root.is_object() && root.contains("preset") && root["preset"].is_object()))
        return false;

    nlohmann::json& preset = root["preset"];
    nlohmann::json& metadata = std::invoke([&preset]() -> nlohmann::json& {
        if (! preset.contains("metadata"))
        {
            nlohmann::json& m = preset["metadata"] = nlohmann::json::object();
            return m;
        }

        nlohmann::json& m = preset["metadata"];
        if (! m.is_object())
            m = nlohmann::json::object();
        return m;
    });

    metadata[key] = value;

    safeJsonSave(root, filename);
   #ifndef _WIN32
    sync();
   #endif
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::updatePresetNameInFile(const char* const filename, const char* const name)
{
    mod_log_debug("updatePresetNameInFile(\"%s\", \"%s\")", filename, name);
    assert(filename != nullptr);
    assert(name != nullptr);

    nlohmann::json root;
    if (! loadPresetRootFromFile(filename, root))
        return false;
    if (! (root.is_object() && root.contains("preset") && root["preset"].is_object()))
        return false;

    nlohmann::json& preset = root["preset"];
    preset["name"] = name;

    safeJsonSave(root, filename);
   #ifndef _WIN32
    sync();
   #endif
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::loadCurrentPresetFromFile(const char* const filename,
                                              const bool replaceDefault,
                                              const bool discardMetadata)
{
    mod_log_debug("loadCurrentPresetFromFile(\"%s\", %s, %s)",
                  filename, bool2str(replaceDefault), bool2str(discardMetadata));

    const Host::NonBlockingScopeWithAudioFades hnbs(_host);

    // unload old preset plugins
    if (_current.numLoadedPlugins != 0)
    {
        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(_current.chains[row].blocks[bl]))
                    continue;

                if (const HostBlockPair hbp = _mapper.remove(_current.preset, row, bl); hbp.id != kMaxHostInstances)
                    hostRemoveBlockPair(hbp);
            }
        }

        _current.numLoadedPlugins = 0;
    }
    else
    {
        hostDisconnectChainEndpoints(0);
    }

    // load new preset data
    {
        nlohmann::json j;
        if (loadPresetFromFile(filename, j))
            jsonPresetLoad(_current, j, discardMetadata);
        else
            resetPreset(_current);
    }

    _current.defaultScene = _current.scene;
    _current.filename = filename;

    if (replaceDefault)
        _presets[_current.preset].copy(_current);

    // load new preset
    hostLoadPreset(_current.preset);

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::preloadPresetFromFile(const uint8_t preset, const char* const filename, const bool discardMetadata)
{
    mod_log_debug("preloadPresetFromFile(%u, \"%s\", %s)", preset, filename, bool2str(discardMetadata));
    assert(preset < NUM_PRESETS_PER_BANK);
    assert_return(preset != _current.preset, false);

    // load initial json object
    nlohmann::json j;
    const bool loaded = loadPresetFromFile(filename, j);

    // load preset data
    Preset presetdata;
    resetPresetPorts(presetdata, false);

    if (loaded)
        jsonPresetLoad(presetdata, j, discardMetadata);
    else
        resetPreset(presetdata);

    presetdata.filename = filename;

    // unload old preset
    {
        const Preset& oldpreset = _presets[preset];

        const Host::NonBlockingScope hnbs(_host);

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(oldpreset.chains[row].blocks[bl]))
                    continue;

                if (const HostBlockPair hbp = _mapper.remove(preset, row, bl); hbp.id != kMaxHostInstances)
                    hostRemoveBlockPair(hbp);
            }
        }
    }

    // assign and preload new preset
    // optimization: use swap instead of copy as we dont need `presetdata` after this
    std::swap(_presets[preset], presetdata);

    {
        const Host::NonBlockingScope hnbs(_host);
        hostLoadPreset(preset);
    }

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::saveCurrentPresetToFile(const char* const filename)
{
    mod_log_debug("saveCurrentPresetToFile(\"%s\")", filename);

    nlohmann::json j;
    try {
        j["version"] = JSON_PRESET_VERSION_CURRENT;
        j["type"] = "preset";
        j["preset"] = nlohmann::json::object({});
    } catch (...) {
        return false;
    }

    if (_current.dirty)
    {
        _current.dirty = false;
        _current.uuid = generateUUID();

        // reset all temporary scenes
        const uint8_t scene = _current.scene;

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            ChainRow& chaindata(_current.chains[row]);

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                Block& blockdata(chaindata.blocks[bl]);
                if (isNullBlock(blockdata))
                    continue;

                if (! blockdata.meta.enable.hasScenes)
                {
                    blockdata.scenes.enableValues.fill(blockdata.enabled);
                    blockdata.scenes.lastSavedEnableValues.fill(blockdata.enabled);
                }
                else
                {
                    blockdata.scenes.enableValues[scene] = blockdata.enabled;
                    blockdata.scenes.lastSavedEnableValues[scene] = blockdata.enabled;
                }
                blockdata.meta.enable.tempSceneState = kTemporarySceneNone;

                for (Parameter& paramdata : blockdata.parameters)
                {
                    if (isNullURI(paramdata.symbol))
                        break;
                    if ((paramdata.meta.flags & Lv2ParameterNotAllowedInScenes) != 0)
                        continue;
                    if ((paramdata.meta.flags & Lv2ParameterInScene) == 0)
                    {
                        paramdata.scenes.values.fill(paramdata.value);
                        paramdata.scenes.lastSavedValues.fill(paramdata.value);
                    }
                    else
                    {
                        paramdata.scenes.values[scene] = paramdata.value;
                        paramdata.scenes.lastSavedValues[scene] = paramdata.value;
                    }
                    paramdata.meta.tempSceneState = kTemporarySceneNone;
                }
            }
        }

        for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
        {
            if (_current.scenes[s].state == kSceneInUseTemporarily)
                _current.scenes[s].state = kSceneInUse;
        }
    }

    // copy current data into preset data
    _presets[_current.preset].copy(static_cast<Preset&>(_current));

    jsonPresetSave(_current, j["preset"]);

    safeJsonSave(j, filename);
   #ifndef _WIN32
    sync();
   #endif

    _current.defaultScene = _current.scene;
    _current.filename = filename;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::reorderPresets(const uint8_t orig, const uint8_t dest)
{
    mod_log_debug("reorderPresets(%u, %u)", orig, dest);
    assert(orig < NUM_PRESETS_PER_BANK);
    assert(dest < NUM_PRESETS_PER_BANK);

    if (orig == dest)
    {
        mod_log_warn("reorderPresets(%u, %u) - orig == dest, rejected", orig, dest);
        return false;
    }

    // moving preset backwards to the left
    // a b c!
    // a c! b
    // c! a b
    if (orig > dest)
    {
        for (int i = orig; i > dest; --i)
        {
            std::swap(_presets[i], _presets[i - 1]);
            _mapper.swapPresets(i, i - 1);

            // swap filenames again for keeping the originals
            std::swap(_presets[i].filename, _presets[i - 1].filename);

            // swap the underlying preset files
            swapFiles(_presets[i].filename, _presets[i - 1].filename);
        }
    }

    // moving preset forward to the right
    // a! b c
    // b !a c
    // b c a!
    else
    {
        for (int i = orig; i < dest; ++i)
        {
            std::swap(_presets[i], _presets[i + 1]);
            _mapper.swapPresets(i, i + 1);

            // swap filenames again for keeping the originals
            std::swap(_presets[i].filename, _presets[i + 1].filename);

            // swap the underlying preset files
            swapFiles(_presets[i].filename, _presets[i + 1].filename);
        }
    }


   #ifndef _WIN32
    sync();
   #endif

    uint8_t preset = _current.preset;

    if (preset >= std::min(orig, dest) && preset <= std::max(orig, dest))
    {
        // current preset matches orig, moving it to dest
        if (preset == orig)
            preset = dest;

        // current preset matches dest, moving it by +1 or -1 accordingly
        else if (preset == dest)
            preset += orig > dest ? 1 : -1;

        // current preset > dest, moving +1
        else if (preset > dest)
            ++preset;

        // current preset < dest, moving -1
        else
            --preset;
    }

    assert(preset < NUM_PRESETS_PER_BANK);

    _current.preset = preset;
    _current.defaultScene = _presets[preset].scene;
    _current.filename = _presets[preset].filename;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::swapPresets(const uint8_t presetA, const uint8_t presetB, const bool swapFiles)
{
    mod_log_debug("swapPresets(%u, %u, %s)", presetA, presetB, bool2str(swapFiles));
    assert(presetA < NUM_PRESETS_PER_BANK);
    assert(presetB < NUM_PRESETS_PER_BANK);
    assert(presetA != presetB);

    // swap data first
    std::swap(_presets[presetA], _presets[presetB]);
    _mapper.swapPresets(presetA, presetB);

    // swap filenames again for keeping the originals
    std::swap(_presets[presetA].filename, _presets[presetB].filename);

    // swap the underlying preset files if requested
    if (swapFiles)
        ::swapFiles(_presets[presetA].filename, _presets[presetB].filename);

   #ifndef _WIN32
    sync();
   #endif

    // adjust data for current preset, if matching
    if (_current.preset == presetA)
    {
        _current.preset = presetB;
        _current.defaultScene = _presets[presetB].scene;
        // NOTE setting filename used to be under a `if (swapFiles)` which is always `false` for our usecases
        // leaving a note here in case we get into issues later, perhaps if we ever need `swapFiles` to be `true`
        _current.filename = _presets[presetB].filename;
    }
    else if (_current.preset == presetB)
    {
        _current.preset = presetA;
        _current.defaultScene = _presets[presetA].scene;
        _current.filename = _presets[presetA].filename;
    }
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::saveCurrentPreset()
{
    mod_log_debug("saveCurrentPreset()");

    if (_current.filename.empty())
        return false;

    return saveCurrentPresetToFile(_current.filename.c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::clearCurrentPreset()
{
    mod_log_debug("clearCurrentPreset()");

    clearAllSceneData();

    _current.uuid = generateUUID();

    if (_current.numLoadedPlugins == 0)
        return;

    const Host::NonBlockingScopeWithAudioFades hnbs(_host);

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            if (!isNullBlock(_current.chains[row].blocks[bl]))
                hostRemoveInstanceForBlock(row, bl);

            resetBlock(_current.chains[row].blocks[bl]);
        }
    }

    for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
    {
        _current.bindings[hwid].value = 0.0;
        _current.bindings[hwid].name.clear();
        _current.bindings[hwid].parameters.clear();
    }

    _current.numLoadedPlugins = 0;
    _current.dirty = true;

    // direct connections
    hostConnectChainEndpoints(0);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::clearCurrentPresetBackground()
{
    mod_log_debug("clearCurrentPresetBackground()");

    _current.background.color = 0;
    _current.background.style.clear();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::regenUUID()
{
    mod_log_debug("regenUUID()");

    _current.uuid = generateUUID();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setPresetFilename(const uint8_t preset, const char* const filename)
{
    mod_log_debug("setPresetFilename(%u, \"%s\")", preset, filename);
    assert(preset < NUM_PRESETS_PER_BANK);

    _presets[preset].filename = filename;

    if (_current.preset == preset)
        _current.filename = filename;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setPresetName(const uint8_t preset, const char* const name)
{
    mod_log_debug("setPresetName(%u, \"%s\")", preset, name);

    if (_current.preset == preset)
    {
        if (_current.name != name)
        {
            _current.name = name;
            _current.dirty = true;
        }
        return;
    }

    if (_presets[preset].name != name)
    {
        _presets[preset].name = name;
        updatePresetNameInFile(_presets[preset].filename.c_str(), name);
    }
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::enableBlock(const uint8_t row, const uint8_t block, const bool enable, const SceneMode sceneMode)
{
    mod_log_debug("enableBlock(%u, %u, %s, %d:%s)", row, block, bool2str(enable), sceneMode, SceneMode2Str(sceneMode));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances, false);

    if (!blockdata.meta.enable.changesNotSavedToPreset)
    {
        _current.dirty = true;

        switch (sceneMode)
        {
        case kSceneModeActivate:
            if (! blockdata.meta.enable.hasScenes)
            {
                ++blockdata.meta.numParametersInScenes;
                blockdata.meta.enable.hasScenes = true;

                // set original value for all other scenes
                for (uint8_t scene = 0; scene < NUM_SCENES_PER_PRESET; ++scene)
                {
                    if (_current.scene == scene)
                        continue;
                    blockdata.scenes.enableValues[scene] = blockdata.enabled;
                    blockdata.scenes.lastSavedEnableValues[scene] = blockdata.enabled;
                }
            }
            // set new value for current scene
            blockdata.scenes.enableValues[_current.scene] = enable;
            blockdata.scenes.lastSavedEnableValues[_current.scene] = enable;
            assert(blockdata.meta.enable.tempSceneState == kTemporarySceneNone);
            break;

        case kSceneModeActivateTemporarily:
            if (! blockdata.meta.enable.hasScenes)
            {
                ++blockdata.meta.numParametersInScenes;
                blockdata.meta.enable.hasScenes = true;

                // set original value for all other scenes
                for (uint8_t scene = 0; scene < NUM_SCENES_PER_PRESET; ++scene)
                {
                    if (_current.scene == scene)
                        continue;
                    blockdata.scenes.enableValues[scene] = blockdata.enabled;
                }

                assert(blockdata.meta.enable.tempSceneState != kTemporarySceneActivate);
                blockdata.meta.enable.tempSceneState = blockdata.meta.enable.tempSceneState == kTemporarySceneNone
                                                    ? kTemporarySceneActivate
                                                    : kTemporarySceneNone;
            }
            // set new value for current scene
            blockdata.scenes.enableValues[_current.scene] = enable;
            break;

        case kSceneModeClear:
            if (blockdata.meta.enable.hasScenes)
            {
                --blockdata.meta.numParametersInScenes;
                blockdata.meta.enable.hasScenes = false;
            }
            // blockdata.scenes.enableValues.fill(enable);
            // blockdata.scenes.lastSavedEnableValues.fill(enable);
            assert(blockdata.meta.enable.tempSceneState == kTemporarySceneNone);
            break;

        case kSceneModeClearTemporarily:
            if (blockdata.meta.enable.hasScenes)
            {
                --blockdata.meta.numParametersInScenes;
                blockdata.meta.enable.hasScenes = false;

                assert(blockdata.meta.enable.tempSceneState != kTemporarySceneClear);
                blockdata.meta.enable.tempSceneState = blockdata.meta.enable.tempSceneState == kTemporarySceneNone
                                                    ? kTemporarySceneClear
                                                    : kTemporarySceneNone;
            }
            // blockdata.scenes.enableValues.fill(enable);
            break;

        case kSceneModeUpdate:
            if (blockdata.meta.enable.hasScenes)
            // {
            //     blockdata.scenes.enableValues.fill(enable);
            //     blockdata.scenes.lastSavedEnableValues.fill(enable);
            // }
            // else
            {
                blockdata.scenes.enableValues[_current.scene] = enable;
                blockdata.scenes.lastSavedEnableValues[_current.scene] = enable;
            }
            assert(blockdata.meta.enable.tempSceneState == kTemporarySceneNone);
            break;

        case kSceneModeUpdateTemporarily:
            if (blockdata.meta.enable.hasScenes)
            //     blockdata.scenes.enableValues.fill(enable);
            // else
                blockdata.scenes.enableValues[_current.scene] = enable;
            break;
        }

        if (blockdata.meta.enable.hasScenes && blockdata.meta.enable.tempSceneState == kTemporarySceneNone)
            _current.scenes[_current.scene].state = kSceneInUse;
    }

    if (blockdata.meta.enable.hwbinding != UINT8_MAX)
    {
        Bindings& bindings(_current.bindings[blockdata.meta.enable.hwbinding]);
        assert(!bindings.parameters.empty());

        ParameterBinding& binding = bindings.parameters.front();

        if (bindings.parameters.size() == 1 &&
            (binding.row == row && binding.block == block && binding.meta.isBypass))
        {
            bindings.value = enable ? binding.max : binding.min;
        }
    }

    blockdata.enabled = enable;

    hostBypassBlockPair(hbp, !enable);

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::reorderBlock(const uint8_t row, const uint8_t orig, const uint8_t dest)
{
    mod_log_debug("reorderBlock(%u, %u, %u)", row, orig, dest);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(orig < NUM_BLOCKS_PER_PRESET);
    assert(dest < NUM_BLOCKS_PER_PRESET);

    if (orig == dest)
    {
        mod_log_warn("reorderBlock(%u, %u, %u) - orig == dest, rejected", row, orig, dest);
        return false;
    }

    ChainRow& chain = _current.chains[row];

    // check if we need to re-do any connections
    bool reconnect = false;
    const bool blockIsEmpty = isNullBlock(chain.blocks[orig]);
    const uint8_t left = std::min(orig, dest);
    const uint8_t right = std::max(orig, dest);
    const uint8_t blockStart = std::max(0, left - 1);
    const uint8_t blockEnd = std::min(NUM_BLOCKS_PER_PRESET - 1, right + 1);

    for (uint8_t i = blockStart; i <= blockEnd; ++i)
    {
        if (orig == i)
            continue;
        if (isNullBlock(chain.blocks[i]))
            continue;
        reconnect = true;
        break;
    }

    if (blockIsEmpty && ! reconnect)
    {
        mod_log_warn("reorderBlock(%u, %u, %u) - there is nothing to reorder, rejected", row, orig, dest);
        return false;
    }

    mod_log_info("reorderBlock(%u, %u, %u) - reconnect %s, blockIsEmpty %s, start %u, end %u",
                 row, orig, dest, bool2str(reconnect), bool2str(blockIsEmpty), blockStart, blockEnd);

    const Host::NonBlockingScopeWithAudioFades hnbs(_host);

    if (reconnect && ! blockIsEmpty)
    {
        hostDisconnectAllBlockInputs(row, orig);
        hostDisconnectAllBlockOutputs(row, orig);
    }

    // moving block backwards to the left
    // a b c d e! f
    // a b c e! d f
    // a b e! c d f
    // a e! b c d f
    if (orig > dest)
    {
        for (int i = orig; i > dest; --i)
        {
            if (reconnect && !isNullBlock(chain.blocks[i - 1]))
            {
                hostDisconnectAllBlockInputs(row, i - 1);
                hostDisconnectAllBlockOutputs(row, i - 1);
            }
            std::swap(chain.blocks[i], chain.blocks[i - 1]);
        }
    }

    // moving block forward to the right
    // a b! c d e f
    // a c b! d e f
    // a c d b! e f
    // a c d e b! f
    else
    {
        for (int i = orig; i < dest; ++i)
        {
            if (reconnect && !isNullBlock(chain.blocks[i + 1]))
            {
                hostDisconnectAllBlockInputs(row, i + 1);
                hostDisconnectAllBlockOutputs(row, i + 1);
            }
            std::swap(chain.blocks[i], chain.blocks[i + 1]);
        }
    }

    _mapper.reorder(_current.preset, row, orig, dest);

    if (reconnect)
        hostEnsureStereoChain(_current.preset, row, blockStart);

    // update bindings
    for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
    {
        if (std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters); ! bindings.empty())
        {
            for (ParameterBindingIterator it = bindings.begin(), end = bindings.end(); it != end; ++it)
            {
                if (it->row != row)
                    continue;
                if (it->block < left || it->block > right)
                    continue;

                uint8_t block = it->block;
                const Block& blockdata = chain.blocks[block];

                // block matches orig, moving it to dest
                if (block == orig)
                    block = dest;

                // block matches dest, moving it by +1 or -1 accordingly
                else if (block == dest)
                    block += orig > dest ? 1 : -1;

                // block > dest, moving +1
                else if (block > dest)
                    ++block;

                // block < dest, moving -1
                else
                    --block;

                assert(block < NUM_BLOCKS_PER_PRESET);

                const float min = it->min;
                const float max = it->max;

                if (it->meta.isBypass)
                {
                    it = bindings.erase(it);
                    it = bindings.insert(it, {
                        .row = row,
                        .block = block,
                        .min = min,
                        .max = max,
                        .parameterSymbol = ":bypass",
                        .meta = {
                            .block = blockdata,
                            .parameterIndex = 0,
                            .isBypass = true,
                        },
                    });
                }
                else
                {
                    const uint8_t parameterIndex = it->meta.parameterIndex;
                    const std::string parameterSymbol = it->parameterSymbol;

                    it = bindings.erase(it);
                    it = bindings.insert(it, {
                        .row = row,
                        .block = block,
                        .min = min,
                        .max = max,
                        .parameterSymbol = parameterSymbol,
                        .meta = {
                            .block = blockdata,
                            .parameterIndex = parameterIndex,
                           #ifndef _DARKGLASS_DEVICE_PABLITO
                            .isBypassParameter = false,
                           #endif
                            .parameter = blockdata.parameters[parameterIndex],
                        },
                    });
                }
            }
        }
    }

    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::replaceBlock(const uint8_t row,
                                 const uint8_t block,
                                 const char* const uri,
                                 const bool clearBindingsForReplacementBlock,
                                 const bool keepCurrentData)
{
    return replaceBlockInternal(row, block, uri, clearBindingsForReplacementBlock, keepCurrentData, {});
}

bool HostConnector::replaceBlockInternal(const uint8_t row,
                                         const uint8_t block,
                                         const char* const uri,
                                         const bool clearBindingsForReplacementBlock,
                                         const bool keepCurrentData,
                                         const std::optional<BlockData>& blockdataSrc)
{
    mod_log_debug("replaceBlock(%u, %u, \"%s\")", row, block, uri);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    assert(!(keepCurrentData && blockdataSrc.has_value()));

    ChainRow& chaindata(_current.chains[row]);
    assert_return(!chaindata.capture[0].empty(), false);

    Block& blockdata(chaindata.blocks[block]);

    std::vector<flushed_param> params;
    params.reserve(MAX_PARAMS_PER_BLOCK);

    // do not change blocks if attempting to replace plugin with itself
    if ((isNullURI(uri) && isNullURI(blockdata.uri)) || (uri != nullptr && blockdata.uri == uri))
    {
        mod_log_debug("replaceBlock(%u, %u, \"%s\"): uri matches old block, will not replace plugin", row, block, uri);

        // reset plugin to defaults
        if (!isNullURI(uri))
        {
            const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
            assert_return(hbp.id != kMaxHostInstances, false);

            std::array<bool, MAX_PARAMS_PER_BLOCK> propsToReset{};

            blockdata.meta.enable.changesNotSavedToPreset = false;
            blockdata.meta.enable.hasScenes = false;
            blockdata.meta.enable.hwbinding = UINT8_MAX;
            blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
            blockdata.meta.numParametersInScenes = 0;

            blockdata.scenes.enableValues.fill(true);
            blockdata.scenes.lastSavedEnableValues.fill(true);

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                    continue;
                if (paramdata.meta.state == Lv2ParameterStateBlocked)
                    continue;

                paramdata.meta.flags &= ~Lv2ParameterInScene;
                paramdata.meta.tempSceneState = kTemporarySceneNone;

                if (isNotEqual(paramdata.value, paramdata.meta.def))
                {
                    paramdata.value = paramdata.meta.def;
                    params.push_back({ paramdata.symbol.c_str(), paramdata.meta.def });
                }

                paramdata.scenes.values.fill(paramdata.value);
                paramdata.scenes.lastSavedValues.fill(paramdata.value);
            }

            _current.dirty = true;

            const Host::NonBlockingScopeWithAudioFades hnbs(_host);

            if (!blockdata.enabled)
            {
                blockdata.enabled = true;
                hostBypassBlockPair(hbp, false);
            }

            for (uint8_t p = 0, size = blockdata.properties.size(); p < size; ++p)
            {
                Property& propdata(blockdata.properties[p]);
                if (isNullURI(propdata.uri))
                    break;
                if ((propdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
                    continue;

                if (propsToReset[p])
                    hostPatchSetBlockPair(hbp, propdata);
            }

            if (! params.empty())
                hostPrerunBlockPair(hbp, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, params);
        }

        return true;
    }

    // check if we can remove the block, might be refused due to sidechain setup
    if (blockdata.meta.numSideOutputs != 0)
    {
        for (uint8_t bl = block + 1; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            if (chaindata.blocks[bl].meta.numSideInputs != 0)
            {
                mod_log_warn("replaceBlock(%u, %u, \"%s\"): cannot remove block, paired with a sidechain input",
                             row, block, uri);
                return false;
            }
        }

        if (row + 1 < NUM_BLOCK_CHAIN_ROWS)
        {
            ChainRow& chaindata2(_current.chains[row + 1]);

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(chaindata2.blocks[bl]))
                    continue;

                mod_log_warn("replaceBlock(%u, %u, \"%s\"): cannot remove block, there is a block on the next chain",
                             row, block, uri);
                return false;
            }
        }
    }

    // store for later use after we change change blockdata
    const uint8_t oldNumSideInputs = blockdata.meta.numSideInputs;

    // early check that we are adding a valid plugin, return early in case of error
    std::shared_ptr<const Lv2Plugin> plugin;
    if (!isNullURI(uri))
    {
        plugin = lv2world.getPluginByURI(uri);
        assert_return(plugin != nullptr, false);
    }

    // we only do changes after verifying that the requested plugin exists and is valid
    // (or if removing a block, so uri is null)
    const Host::NonBlockingScopeWithAudioFades hnbs(_host);

    if (!isNullURI(uri))
    {
        uint8_t numInputs, numOutputs, numSideInputs, numSideOutputs;
        if (!getSupportedPluginIO(plugin, numInputs, numOutputs, numSideInputs, numSideOutputs))
        {
            mod_log_warn("replaceBlock(%u, %u, %s): unsupported IO, rejected", row, block, uri);
            return false;
        }

        if (!isNullBlock(blockdata))
        {
            --_current.numLoadedPlugins;
            if (clearBindingsForReplacementBlock) hostRemoveAllBlockBindings(row, block);
            hostRemoveInstanceForBlock(row, block);
        }

        HostBlockPair hbp = { _mapper.add(_current.preset, row, block), kMaxHostInstances };

        bool added = _host.add(uri, hbp.id);
        if (added)
        {
            mod_log_debug("block %u loaded plugin %s", block, uri);
        }
        else
        {
            mod_log_warn("block %u failed to load plugin %s: %s", block, uri, _host.last_error.c_str());
        }

        if (added)
        {
            ++_current.numLoadedPlugins;

            if (keepCurrentData)
            {
                // name, abbreviation and category assumed to be same between old and new plugin
                assert(blockdata.meta.name == plugin->name);
                assert(blockdata.meta.abbreviation == plugin->abbreviation);
                assert(blockdata.meta.category == plugin->category);
                
                // the only parts of blockdata that should be updated from new plugin's info
                blockdata.uri = plugin->uri;
                blockdata.plugin = plugin;
                blockdata.meta.flags = plugin->flags;
                blockdata.meta.numInputs = numInputs;
                blockdata.meta.numOutputs = numOutputs;
                blockdata.meta.numSideInputs = numSideInputs;
                blockdata.meta.numSideOutputs = numSideOutputs;
            }
            else
            {
                initBlock(blockdata, plugin, numInputs, numOutputs, numSideInputs, numSideOutputs);

                if (blockdataSrc.has_value())
                    applyBlockData(blockdata, blockdataSrc.value());
            }

            if (keepCurrentData || blockdataSrc.has_value())
            {
                if (!blockdata.enabled)
                    _host.bypass(hbp.id, true);

                // TODO: check if also needed for regular replace case
                // previously used only in replaceBlockWhileKeepingData
                for (const Property& propdata : blockdata.properties)
                {
                    if (isNullURI(propdata.uri))
                        break;
                    if ((propdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
                        continue;

                    if (propdata.value != propdata.meta.defpath)
                        _host.patch_set(hbp.id, propdata.uri.c_str(), propdata.value.c_str());
                }
            }

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                    continue;

                // if defttl (default from ttl) does not match running value, make sure to inform the plugin
                if (isNotEqual(paramdata.value, paramdata.meta.defttl))
                    params.push_back({ paramdata.symbol.c_str(), paramdata.value });
                
                // initialize states, because there will be no updates on initial Lv2ParameterStateNone state
                if (keepCurrentData)
                    paramdata.meta.state = Lv2ParameterStateNone;
            }

            _host.pre_run(hbp.id, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, params.size(), params.data());

            hostSetupSideIO(_current.preset, row, block, hbp);
        }
        else
        {
            resetBlock(blockdata);
            _mapper.remove(_current.preset, row, block);
        }
    }
    else if (!isNullBlock(blockdata))
    {
        // remove old block without adding a replacement
        --_current.numLoadedPlugins;
        hostRemoveAllBlockBindings(row, block);
        hostRemoveInstanceForBlock(row, block);
        resetBlock(blockdata);
    }
    else
    {
        mod_log_warn("replaceBlock(%u, %u, %s): already empty, rejected", row, block, uri);
        return false;
    }

    if (!isNullBlock(blockdata))
    {
        // replace old direct connections if this is the first plugin
        if (_current.numLoadedPlugins == 1)
        {
            assert(row == 0);
            hostDisconnectChainEndpoints(0);
            hostConnectBlockToChainInput(row, block);
            hostConnectBlockToChainOutput(row, block);
        }
        // otherwise we need to add ourselves more carefully
        else
        {
            std::array<bool, NUM_BLOCKS_PER_PRESET> loaded;
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                loaded[bl] = !isNullBlock(chaindata.blocks[bl]);

            // find surrounding plugins
            uint8_t before = NUM_BLOCKS_PER_PRESET;
            if (block != 0)
            {
                for (uint8_t b = block - 1; b != UINT8_MAX; --b)
                {
                    if (loaded[b])
                    {
                        before = b;
                        break;
                    }
                }
            }

            uint8_t after = NUM_BLOCKS_PER_PRESET;
            if (block != NUM_BLOCKS_PER_PRESET - 1)
            {
                for (uint8_t bl = block + 1; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                {
                    if (loaded[bl])
                    {
                        after = bl;
                        break;
                    }
                }
            }

            mod_log_debug("replaceBlock add mode before: %u, after: %u | block: %u", before, after, block);

            if (after != NUM_BLOCKS_PER_PRESET)
                hostDisconnectAllBlockInputs(row, after);

            if (before != NUM_BLOCKS_PER_PRESET)
                hostDisconnectAllBlockOutputs(row, before);
            else
                before = 0;

            // disconnect end of next chain
            if (blockdata.meta.numSideInputs != 0)
            {
                assert(row + 1 < NUM_BLOCK_CHAIN_ROWS);

                ChainRow& chain2data(_current.chains[row + 1]);
                assert(!chain2data.capture[0].empty());

                uint8_t last = NUM_BLOCKS_PER_PRESET;
                for (uint8_t b = NUM_BLOCKS_PER_PRESET - 1; b != UINT8_MAX; --b)
                {
                    if (!isNullBlock(chain2data.blocks[b]))
                    {
                        last = b;
                        hostDisconnectAllBlockOutputs(row + 1, b);
                        break;
                    }
                }

                if (last == NUM_BLOCKS_PER_PRESET)
                {
                    _host.disconnect_all(chain2data.capture[0].c_str());

                    if (chain2data.capture[0] != chain2data.capture[1])
                        _host.disconnect_all(chain2data.capture[1].c_str());
                }

                hostEnsureStereoChain(_current.preset, row + 1);
            }

            hostEnsureStereoChain(_current.preset, row, before);
        }

        if (blockdata.meta.numSideOutputs != 0)
        {
            assert(row + 1 < NUM_BLOCK_CHAIN_ROWS);
            hostEnsureStereoChain(_current.preset, row + 1);
        }
    }
    else
    {
        // use direct connections if there are no plugins
        if (_current.numLoadedPlugins == 0)
        {
            hostConnectChainEndpoints(0);
        }
        else
        {
            std::array<bool, NUM_BLOCKS_PER_PRESET> loaded;
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                loaded[bl] = !isNullBlock(chaindata.blocks[bl]);

            // find previous plugin
            uint8_t start = 0;
            if (block != 0)
            {
                for (uint8_t b = block - 1; b != UINT8_MAX; --b)
                {
                    if (loaded[b])
                    {
                        start = b;
                        break;
                    }
                }
            }

            // connect end of next chain
            if (oldNumSideInputs != 0)
            {
                assert(row + 1 < NUM_BLOCK_CHAIN_ROWS);
                hostEnsureStereoChain(_current.preset, row + 1);
            }

            hostEnsureStereoChain(_current.preset, row, start);
        }
    }

    _current.dirty = true;
    return true;
}

bool HostConnector::replaceBlockWhileKeepingCurrentData(const uint8_t row, const uint8_t block, const char* const uri)
{
    mod_log_debug("replaceBlockWhileKeepingCurrentData(%u, %u, \"%s\")", row, block, uri);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(!isNullURI(uri));

    const Block& blockdata = _current.chains[row].blocks[block];
    assert(!isNullURI(blockdata.uri));

    if (blockdata.uri == uri)
    {
        mod_log_warn("replaceBlockWhileKeepingCurrentData(%u, %u, \"%s\") - same uri, rejected", row, block, uri);
        return false;
    }

    if (! replaceBlock(row, block, uri, false, true))
        return false;

    _current.dirty = true;
    return true;
}

bool HostConnector::resetBlock(const uint8_t row, const uint8_t block, const bool resetUserDefaults)
{
    mod_log_debug("resetBlock(%u, %u, %s)", row, block, bool2str(resetUserDefaults));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    Block& blockdata = _current.chains[row].blocks[block];

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances, false);

    std::vector<flushed_param> params;
    params.reserve(MAX_PARAMS_PER_BLOCK);

    std::array<bool, MAX_PARAMS_PER_BLOCK> propsToReset{};

    blockdata.meta.enable.changesNotSavedToPreset = false;
    blockdata.meta.enable.hasScenes = false;
    blockdata.meta.enable.hwbinding = UINT8_MAX;
    blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
    blockdata.meta.numParametersInScenes = 0;

    blockdata.scenes.enableValues.fill(blockdata.enabled);
    blockdata.scenes.lastSavedEnableValues.fill(blockdata.enabled);

    if (resetUserDefaults)
    {
        // reset live default values
        for (uint8_t rowB = 0; rowB < NUM_BLOCK_CHAIN_ROWS; ++rowB)
        {
            for (uint8_t blB = 0; blB < NUM_BLOCKS_PER_PRESET; ++blB)
            {
                Block& blockdataB(_current.chains[rowB].blocks[blB]);
                if (isNullBlock(blockdataB))
                    continue;
                if (blockdataB.uri != blockdata.uri)
                    continue;

                for (uint8_t p = 0, size = blockdata.parameters.size(); p < size; ++p)
                {
                    Parameter& paramdata(blockdata.parameters[p]);
                    if (isNullURI(paramdata.symbol))
                        break;
                    if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                        continue;

                    blockdataB.parameters[p].meta.def = blockdataB.parameters[p].meta.defttl;
                }

                // TODO update default properties
            }
        }

        // remove default preset
        do {
            assert_continue(!blockdata.meta.abbreviation.empty());

            const std::string defdir = getDefaultPluginBundleForBlock(blockdata);

            if (std::filesystem::exists(defdir))
            {
                const std::string resource = "file://" + defdir + "/default.ttl";
                _host.bundle_remove(defdir.c_str(), resource.c_str());
                std::filesystem::remove_all(defdir);
            }
        } while (false);
    }

    for (Parameter& paramdata : blockdata.parameters)
    {;
        if (isNullURI(paramdata.symbol))
            break;
        if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
            continue;
        if (paramdata.meta.state == Lv2ParameterStateBlocked)
            continue;

        paramdata.meta.flags &= ~Lv2ParameterInScene;
        paramdata.meta.tempSceneState = kTemporarySceneNone;

        if (isNotEqual(paramdata.value, paramdata.meta.def))
        {
            paramdata.value = paramdata.meta.def;
            params.push_back({ paramdata.symbol.c_str(), paramdata.meta.def });
        }

        paramdata.scenes.values.fill(paramdata.value);
        paramdata.scenes.lastSavedValues.fill(paramdata.value);
    }

    _current.dirty = true;

    const Host::NonBlockingScopeWithAudioFades hnbs(_host);

    for (uint8_t p = 0, size = blockdata.properties.size(); p < size; ++p)
    {
        Property& propdata(blockdata.properties[p]);
        if (isNullURI(propdata.uri))
            break;
        if ((propdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
            continue;

        if (propsToReset[p])
            hostPatchSetBlockPair(hbp, propdata);
    }

    if (! params.empty())
        hostPrerunBlockPair(hbp, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, params);

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::saveBlockStateAsDefault(const uint8_t row, const uint8_t block)
{
    mod_log_debug("saveBlockStateAsDefault(%u, %u)", row, block);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert(hbp.id != kMaxHostInstances);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert(!isNullBlock(blockdata));

    // save live default values
    for (uint8_t rowB = 0; rowB < NUM_BLOCK_CHAIN_ROWS; ++rowB)
    {
        for (uint8_t blB = 0; blB < NUM_BLOCKS_PER_PRESET; ++blB)
        {
            Block& blockdataB(_current.chains[rowB].blocks[blB]);
            if (isNullBlock(blockdataB))
                continue;
            if (blockdataB.uri != blockdata.uri)
                continue;

            for (uint8_t p = 0, size = blockdata.parameters.size(); p < size; ++p)
            {
                Parameter& paramdata(blockdata.parameters[p]);
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & (Lv2ParameterNotAllowedToChange | Lv2ParameterMayUpdateBlockedState | Lv2ParameterChangesNotSavedToPreset)) != 0)
                    continue;

                blockdataB.parameters[p].meta.def = paramdata.value;
            }

            // TODO update default properties
        }
    }

    // save default preset for next load
    assert_return(!blockdata.meta.abbreviation.empty(), false);

    const std::string defdir = getDefaultPluginBundleForBlock(blockdata);

    if (! _host.preset_save(hbp.id, "Default", defdir.c_str(), "default.ttl"))
        return false;

    // save any extra details in separate file
    nlohmann::json j;
    j["quickpot"] = blockdata.quickpotSymbol;
    safeJsonSave(j, defdir + "/defaults.json");

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::copyBlock(const uint8_t row, const uint8_t block, BlockData& blockdata)
{
    mod_log_debug("copyBlock(%u, %u, ...)", row, block);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    const Block& blockdataSrc(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdataSrc), false);

    blockdata.uri = blockdataSrc.uri;
    blockdata.name = blockdataSrc.meta.name;
    blockdata.quickpotSymbol = blockdataSrc.quickpotSymbol;
    blockdata.enabled = blockdataSrc.meta.enable.changesNotSavedToPreset ? true : blockdataSrc.enabled;

    for (const Parameter& paramdata : blockdataSrc.parameters)
    {
        if (isNullURI(paramdata.symbol))
            break;
        if (! shouldSaveParameterToPreset(paramdata.meta.flags))
            continue;

        blockdata.parameters[paramdata.symbol] = paramdata.value;
    }

    for (const Property& propdata : blockdataSrc.properties)
    {
        if (isNullURI(propdata.uri))
            break;
        if (! shouldSavePropertyToPreset(propdata.meta.flags))
            continue;

        blockdata.properties[propdata.uri] = propdata.value;
    }

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::canPasteBlock(const uint8_t row,
                                  const uint8_t block,
                                  const BlockData& blockdata,
                                  const bool replaceExisting) const
{
    mod_log_debug("canPasteBlock(%u, %u, ..., %s)", row, block, bool2str(replaceExisting));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    if (isNullBlock(blockdata))
        return false;
    if (! replaceExisting && ! isNullBlock(_current.chains[row].blocks[block]))
        return false;
    if (_current.chains[row].capture[0].empty())
        return false;

    // NOTE plugin might have been removed since copying
    std::shared_ptr<const Lv2Plugin> plugin = lv2world.getPluginByURI(blockdata.uri.c_str());
    if (plugin == nullptr)
        return false;

    uint8_t numInputs, numOutputs, numSideInputs, numSideOutputs;
    if (!getSupportedPluginIO(plugin, numInputs, numOutputs, numSideInputs, numSideOutputs))
    {
        mod_log_warn("canPasteBlock(%u, %u, ..., %s): unsupported IO, rejected",
                     row,
                     block,
                     bool2str(replaceExisting));
        return false;
    }

    if (numSideInputs != 0 && (row != 0 || ! canAddSidechainInput(row, block)))
        return false;
    if (numSideOutputs != 0 && (row != 0 || ! canAddSidechainOutput(row, block)))
        return false;

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::pasteBlock(const uint8_t row,
                               const uint8_t block,
                               const BlockData& blockdata,
                               const bool replaceExisting)
{
    mod_log_debug("pasteBlock(%u, %u, ..., %s)", row, block, bool2str(replaceExisting));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    if (! canPasteBlock(row, block, blockdata, replaceExisting))
    {
        mod_log_warn("pasteBlock(%u, %u, ..., %s) - cannot paste here, rejected",
                     row,
                     block,
                     bool2str(replaceExisting));
        return false;
    }

    // NOTE replacing a block with the same URI clears it, so clear it first
    if (_current.chains[row].blocks[block].uri == blockdata.uri && ! replaceBlockInternal(row, block, nullptr))
        return false;

    return replaceBlockInternal(row, block, blockdata.uri.c_str(), true, false, blockdata);
}

// --------------------------------------------------------------------------------------------------------------------

#if NUM_BLOCK_CHAIN_ROWS != 1

bool HostConnector::swapBlockRow(const uint8_t row,
                                 const uint8_t block,
                                 const uint8_t emptyRow,
                                 const uint8_t emptyBlock)
{
    mod_log_debug("swapBlockRow(%u, %u, %u, %u)", row, block, emptyRow, emptyBlock);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(emptyRow < NUM_BLOCK_CHAIN_ROWS);
    assert(emptyBlock < NUM_BLOCKS_PER_PRESET);
    assert(row != emptyRow);
    assert(!_current.chains[row].capture[0].empty());
    assert(!_current.chains[emptyRow].capture[0].empty());
    assert(!isNullBlock(_current.chains[row].blocks[block]));
    assert(isNullBlock(_current.chains[emptyRow].blocks[emptyBlock]));

    // scope for fade-out, disconnect, reconnect, fade-in
    {
        const Host::NonBlockingScopeWithAudioFades hnbs(_host);

        // step 1: disconnect all ports from moving block
        hostDisconnectAllBlockInputs(row, block);
        hostDisconnectAllBlockOutputs(row, block);

        // step 2: disconnect sides of chain that gets new block
        if (emptyBlock != 0)
        {
            for (uint8_t bl = emptyBlock - 1; bl != 0; --bl)
            {
                if (isNullBlock(_current.chains[emptyRow].blocks[bl]))
                    continue;

                hostDisconnectAllBlockOutputs(emptyRow, bl);
                break;
            }
        }

        if (emptyBlock != NUM_BLOCKS_PER_PRESET - 1)
        {
            for (uint8_t bl = emptyBlock + 1; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(_current.chains[emptyRow].blocks[bl]))
                    continue;

                hostDisconnectAllBlockInputs(emptyRow, bl);
                break;
            }
        }

        // step 3: swap data
        std::swap(_current.chains[row].blocks[block], _current.chains[emptyRow].blocks[emptyBlock]);

        _mapper.swapBlocks(_current.preset, row, block, emptyRow, emptyBlock);

        const Block& blockdata = _current.chains[emptyRow].blocks[emptyBlock];

        for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
        {
            if (std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters); ! bindings.empty())
            {
                for (ParameterBindingIterator it = bindings.begin(), end = bindings.end(); it != end; ++it)
                {
                    if (it->row != row || it->block != block)
                        continue;

                    const float min = it->min;
                    const float max = it->max;

                    if (it->meta.isBypass)
                    {
                        it = bindings.erase(it);
                        it = bindings.insert(it, {
                            .row = emptyRow,
                            .block = emptyBlock,
                            .min = min,
                            .max = max,
                            .parameterSymbol = ":bypass",
                            .meta = {
                                .block = blockdata,
                                .parameterIndex = 0,
                                .isBypass = true,
                            },
                        });
                    }
                    else
                    {
                        const uint8_t parameterIndex = it->meta.parameterIndex;
                        const std::string parameterSymbol = it->parameterSymbol;

                        it = bindings.erase(it);
                        it = bindings.insert(it, {
                            .row = emptyRow,
                            .block = emptyBlock,
                            .min = min,
                            .max = max,
                            .parameterSymbol = parameterSymbol,
                            .meta = {
                                .block = blockdata,
                                .parameterIndex = parameterIndex,
                               #ifndef _DARKGLASS_DEVICE_PABLITO
                                .isBypassParameter = false,
                               #endif
                                .parameter = blockdata.parameters[parameterIndex],
                            },
                        });
                    }
                }
            }
        }

        // step 4: reconnect ports
        hostEnsureStereoChain(_current.preset, row, emptyBlock - (emptyBlock != 0 ? 1 : 0));

        // NOTE previous call already handles sidechain connections
        if (_current.chains[row].blocks[emptyBlock].meta.numSideOutputs == 0)
            hostEnsureStereoChain(_current.preset, emptyRow, block - (block != 0 ? 1 : 0));
    }

    _current.dirty = true;
    return true;
}

#endif // NUM_BLOCK_CHAIN_ROWS != 1

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::switchPreset(const uint8_t preset)
{
    mod_log_debug("switchPreset(%u)", preset);
    assert(preset < NUM_PRESETS_PER_BANK);

    if (_current.preset == preset)
        return false;

    // store previous active preset in memory before doing anything
    const uint8_t prevPreset = _current.preset;
    const uint8_t prevNumLoadedPlugins = _current.numLoadedPlugins;
    Preset prev;
    prev.copy(_current);

    // copy new preset to current data
    static_cast<Preset&>(_current).copy(_presets[preset]);
    _current.preset = preset;
    _current.defaultScene = _current.scene;

    // switch previous preset with new one
    hostSwitchPreset(prev, prevPreset, prevNumLoadedPlugins);
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::renamePreset(const uint8_t preset, const char* const name)
{
    mod_log_debug("renamePreset(%u, \"%s\")", preset, name);
    assert(preset < NUM_PRESETS_PER_BANK);
    assert(name != nullptr);

    if (_current.preset == preset)
        return setCurrentPresetName(name);

    _presets[preset].name = name;

    // also modify preset file, keeping the root object intact
    updatePresetNameInFile(_presets[preset].filename.c_str(), name);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::clearAllScenes()
{
    mod_log_debug("clearAllScenes()");

    clearAllSceneData();

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            Block& blockdata(_current.chains[row].blocks[bl]);
            if (isNullBlock(blockdata))
                continue;

            blockdata.meta.enable.hasScenes = false;
            blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
            blockdata.meta.numParametersInScenes = 0;

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                    continue;

                paramdata.meta.flags &= ~Lv2ParameterInScene;
                paramdata.meta.tempSceneState = kTemporarySceneNone;

                // paramdata.scenes.values.fill(paramdata.value);
                // paramdata.scenes.lastSavedValues.fill(paramdata.value);
            }
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::clearScene(const uint8_t scene)
{
    mod_log_debug("clearScene(%u)", scene);
    assert(scene < NUM_SCENES_PER_PRESET);

    if (_current.scenes[scene].state == HostConnector::kSceneUnused)
        return;

    _current.scenes[scene].state = HostConnector::kSceneUnused;
    _current.scenes[scene].name.clear();

    _current.dirty = true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::copyScene(const uint8_t orig, const uint8_t dest)
{
    mod_log_debug("copyScene(%u, %u)", orig, dest);
    assert(orig < NUM_SCENES_PER_PRESET);
    assert(dest < NUM_SCENES_PER_PRESET);

    if (orig == dest)
    {
        mod_log_warn("copyScene(%u, %u) - orig == dest, rejected", orig, dest);
        return false;
    }

    if (_current.scenes[orig].state != HostConnector::kSceneUnused)
    {
        _current.scenes[dest].name = _current.scenes[orig].name;
        _current.scenes[dest].state = HostConnector::kSceneInUse;
        copySceneData(orig, dest);

        if (_current.scene == dest)
            switchScene(dest, true);
    }
    else
    {
        clearScene(dest);
    }

    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

// std::vector<bool> cannot swap values directly, give it a little hand...
static void vector_bool_swap(std::vector<bool>& vector, uint8_t a, uint8_t b)
{
    const bool tmp = vector[b];
    vector[b] = vector[a];
    vector[a] = tmp;
}

bool HostConnector::reorderScenes(const uint8_t orig, const uint8_t dest)
{
    mod_log_debug("reorderScenes(%u, %u)", orig, dest);
    assert(orig < NUM_SCENES_PER_PRESET);
    assert(dest < NUM_SCENES_PER_PRESET);

    if (orig == dest)
    {
        mod_log_warn("reorderScenes(%u, %u) - orig == dest, rejected", orig, dest);
        return false;
    }

    const auto swapScenes = [=](const uint8_t sceneA, const uint8_t sceneB)
    {
        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                Block& blockdata(_current.chains[row].blocks[bl]);
                if (isNullBlock(blockdata))
                    continue;
                if (blockdata.meta.numParametersInScenes == 0)
                    continue;

                vector_bool_swap(blockdata.scenes.enableValues, sceneA, sceneB);
                vector_bool_swap(blockdata.scenes.lastSavedEnableValues, sceneA, sceneB);

                for (Parameter& paramdata : blockdata.parameters)
                {
                    if (isNullURI(paramdata.symbol))
                        break;
                    if ((paramdata.meta.flags & Lv2ParameterNotAllowedInScenes) != 0)
                        continue;

                    std::swap(paramdata.scenes.values[sceneA], paramdata.scenes.values[sceneB]);
                    std::swap(paramdata.scenes.lastSavedValues[sceneA], paramdata.scenes.lastSavedValues[sceneB]);
                }
            }
        }

        std::swap(_current.scenes[sceneA], _current.scenes[sceneB]);
    };

    // moving preset backwards to the left
    // a b c!
    // a c! b
    // c! a b
    if (orig > dest)
    {
        for (int i = orig; i > dest; --i)
            swapScenes(i, i - 1);
    }

    // moving preset forward to the right
    // a! b c
    // b !a c
    // b c a!
    else
    {
        for (int i = orig; i < dest; ++i)
            swapScenes(i, i + 1);
    }

    uint8_t scene = _current.scene;

    if (scene >= std::min(orig, dest) && scene <= std::max(orig, dest))
    {
        // current scene matches orig, moving it to dest
        if (scene == orig)
            scene = dest;

        // current scene matches dest, moving it by +1 or -1 accordingly
        else if (scene == dest)
            scene += orig > dest ? 1 : -1;

        // current scene > dest, moving +1
        else if (scene > dest)
            ++scene;

        // current scene < dest, moving -1
        else
            --scene;
    }

    assert(scene < NUM_SCENES_PER_PRESET);

    if (_current.defaultScene == _current.scene)
        _current.defaultScene = scene;

    _current.scene = scene;
    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::swapScenes(const uint8_t sceneA, const uint8_t sceneB)
{
    mod_log_debug("swapScenes(%u, %u)", sceneA, sceneB);
    assert(sceneA < NUM_SCENES_PER_PRESET);
    assert(sceneB < NUM_SCENES_PER_PRESET);
    assert(sceneA != sceneB);

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            Block& blockdata(_current.chains[row].blocks[bl]);
            if (isNullBlock(blockdata))
                continue;
            if (blockdata.meta.numParametersInScenes == 0)
                continue;

            vector_bool_swap(blockdata.scenes.enableValues, sceneA, sceneB);
            vector_bool_swap(blockdata.scenes.lastSavedEnableValues, sceneA, sceneB);

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & Lv2ParameterNotAllowedInScenes) != 0)
                    continue;

                std::swap(paramdata.scenes.values[sceneA], paramdata.scenes.values[sceneB]);
                std::swap(paramdata.scenes.lastSavedValues[sceneA], paramdata.scenes.lastSavedValues[sceneB]);
            }
        }
    }

    std::swap(_current.scenes[sceneA], _current.scenes[sceneB]);

    // adjust data for current scene, if matching
    if (_current.scene == sceneA)
        _current.scene = sceneB;
    else if (_current.scene == sceneB)
        _current.scene = sceneA;

    // adjust data for default scene, if matching
    if (_current.defaultScene == sceneA)
        _current.defaultScene = sceneB;
    else if (_current.defaultScene == sceneB)
        _current.defaultScene = sceneA;

    // set preset as dirty
    _current.dirty = true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::switchScene(const uint8_t scene, const bool switchEvenIfSameScene, const bool discardIfUnused)
{
    mod_log_debug("switchScene(%u, %s, %s)", scene, bool2str(switchEvenIfSameScene), bool2str(discardIfUnused));
    assert(scene < NUM_SCENES_PER_PRESET);

    if (_current.scene == scene && ! switchEvenIfSameScene)
        return false;

    // preallocating some data
    std::vector<flushed_param> params;
    params.reserve(MAX_PARAMS_PER_BLOCK);

    // preset was clean, indicate partially dirty state (only scene changed)
    if (_current.dirty == 0)
    {
        _current.dirty = -1 - _current.scene;
    }
    // preset is partially dirty (only scene changed)
    else if (_current.dirty < 0)
    {
        // unset dirty state if changing back to preset saved scene
        if (_current.dirty == -1 - scene)
            _current.dirty = false;
    }

    const bool activateNewScene = _current.scenes[scene].state == kSceneUnused;
    const uint8_t previousScene = _current.scene;

    if (_current.scenes[previousScene].state == kSceneInUseTemporarily)
        _current.scenes[previousScene].state = discardIfUnused ? kSceneUnused : kSceneInUse;

    _current.scene = scene;

    if (activateNewScene)
    {
        _current.scenes[scene].name.clear();
        _current.scenes[scene].state = kSceneInUseTemporarily;
    }

    bool blockEnabled;
    float paramValue;

    const Host::NonBlockingScope hnbs(_host);

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            Block& blockdata(_current.chains[row].blocks[bl]);
            if (isNullBlock(blockdata))
                continue;

            const HostBlockPair hbp = _mapper.get(_current.preset, row, bl);
            if (hbp.id == kMaxHostInstances)
                continue;

            params.clear();

            // revert temp scene state
            switch (blockdata.meta.enable.tempSceneState)
            {
            case kTemporarySceneNone:
                if (discardIfUnused)
                    blockdata.scenes.enableValues[previousScene] = blockdata.scenes.lastSavedEnableValues[previousScene];
                break;
            case kTemporarySceneActivate:
                assert(blockdata.meta.enable.hasScenes);
                --blockdata.meta.numParametersInScenes;
                blockdata.meta.enable.hasScenes = false;
                blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
                blockdata.scenes.enableValues[previousScene] = blockdata.scenes.lastSavedEnableValues[previousScene];
                break;
            case kTemporarySceneClear:
                assert(!blockdata.meta.enable.hasScenes);
                ++blockdata.meta.numParametersInScenes;
                blockdata.meta.enable.hasScenes = true;
                blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
                blockdata.scenes.enableValues[previousScene] = blockdata.scenes.lastSavedEnableValues[previousScene];
                break;
            }

            blockEnabled = blockdata.meta.enable.hasScenes
                ? (activateNewScene ? blockdata.scenes.lastSavedEnableValues[_current.defaultScene]
                                    : blockdata.scenes.enableValues[scene])
                : blockdata.enabled;

            // bypass/disable first if relevant
            if (blockdata.enabled != blockEnabled && !blockEnabled)
            {
                blockdata.enabled = false;
                hostBypassBlockPair(hbp, true);
            }

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & Lv2ParameterNotAllowedInScenes) != 0)
                    continue;

                // revert temp scene state
                switch (paramdata.meta.tempSceneState)
                {
                case kTemporarySceneNone:
                    if (discardIfUnused)
                        paramdata.scenes.values[previousScene] = paramdata.scenes.lastSavedValues[previousScene];
                    break;
                case kTemporarySceneActivate:
                    assert((paramdata.meta.flags & Lv2ParameterInScene) != 0);
                    --blockdata.meta.numParametersInScenes;
                    paramdata.meta.flags &= ~Lv2ParameterInScene;
                    paramdata.meta.tempSceneState = kTemporarySceneNone;
                    paramdata.scenes.values[previousScene] = paramdata.scenes.lastSavedValues[previousScene];
                    break;
                case kTemporarySceneClear:
                    assert((paramdata.meta.flags & Lv2ParameterInScene) == 0);
                    ++blockdata.meta.numParametersInScenes;
                    paramdata.meta.flags |= Lv2ParameterInScene;
                    paramdata.meta.tempSceneState = kTemporarySceneNone;
                    paramdata.scenes.values[previousScene] = paramdata.scenes.lastSavedValues[previousScene];
                    break;
                }

                paramValue = (paramdata.meta.flags & Lv2ParameterInScene) != 0
                    ? (activateNewScene ? paramdata.scenes.lastSavedValues[_current.defaultScene]
                                        : paramdata.scenes.values[scene])
                    : paramdata.value;

                if (isNotEqual(paramdata.value, paramValue))
                {
                    paramdata.value = paramValue;
                    params.push_back({ paramdata.symbol.c_str(), paramdata.value });
                }

                if (activateNewScene)
                    paramdata.scenes.values[scene] = paramdata.scenes.lastSavedValues[scene] = paramValue;
            }

            hostParamsFlushBlockPair(hbp, LV2_KXSTUDIO_PROPERTIES_RESET_NONE, params);

            // unbypass/enable last if relevant
            if (blockdata.enabled != blockEnabled && blockEnabled)
            {
                blockdata.enabled = true;
                hostBypassBlockPair(hbp, false);
            }

            if (activateNewScene)
                blockdata.scenes.enableValues[scene] = blockdata.scenes.lastSavedEnableValues[scene] = blockEnabled;
        }
    }

    // update binding values
    for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
    {
        Bindings& bindings(_current.bindings[hwid]);

        if (bindings.parameters.empty())
            continue;

        bool foundNonBoolean = false;

        for (const ParameterBinding& binding : bindings.parameters)
        {
            if (binding.meta.isBypass)
                continue;

            assert(binding.meta.parameterIndex < NUM_BLOCKS_PER_PRESET);

            const Block& blockdata = _current.chains[binding.row].blocks[binding.block];
            const Parameter& paramdata = blockdata.parameters[binding.meta.parameterIndex];
            if ((paramdata.meta.flags & Lv2ParameterToggled) != 0)
                continue;

            if (binding.min < binding.max)
                bindings.value = normalized(paramdata.value , binding.min, binding.max);
            else
                bindings.value = 1.f - normalized(paramdata.value , binding.max, binding.min);

            foundNonBoolean = true;
            break;
        }

        if (! foundNonBoolean)
        {
            const ParameterBinding& binding = bindings.parameters.front();
            const Block& blockdata = _current.chains[binding.row].blocks[binding.block];

            if (binding.meta.isBypass)
            {
                bindings.value = blockdata.enabled ? binding.max : binding.min;
            }
            else
            {
                assert(binding.meta.parameterIndex < NUM_BLOCKS_PER_PRESET);

                const Parameter& paramdata = blockdata.parameters[binding.meta.parameterIndex];

                if (binding.min < binding.max)
                    bindings.value = normalized(paramdata.value , binding.min, binding.max);
                else
                    bindings.value = 1.f - normalized(paramdata.value , binding.max, binding.min);
            }
        }
    }

    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::renameScene(const uint8_t scene, const char* const name)
{
    mod_log_debug("renameScene(%u, \"%s\")", scene, name);
    assert(scene < NUM_SCENES_PER_PRESET);
    assert(name != nullptr);

    if (_current.scenes[scene].name == name)
        return false;

    if (_current.scenes[scene].state == HostConnector::kSceneUnused)
    {
        _current.scenes[scene].state = HostConnector::kSceneInUse;

        if (_current.scenes[_current.scene].state != HostConnector::kSceneUnused)
            copySceneData(_current.defaultScene, scene);
    }

    _current.dirty = true;
    _current.scenes[scene].name = name;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::addBlockBinding(const uint8_t hwid, const uint8_t row, const uint8_t block)
{
    mod_log_debug("addBlockBinding(%u, %u, %u)", hwid, row, block);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(blockdata.meta.enable.hwbinding == UINT8_MAX, false);

    blockdata.meta.enable.hwbinding = hwid;

   #ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
    if (kBindingActuatorParamChangesNotSaved[hwid])
    {
        setEnableChangesNotSavedToPreset(blockdata, true);
    }
   #endif

    const size_t numBindings = _current.bindings[hwid].parameters.size();
    if (numBindings == 0)
    {
        _current.bindings[hwid].name = blockdata.meta.name;
        _current.bindings[hwid].value = blockdata.enabled ? 1.f : 0.f;
    }
    else if (numBindings == 1)
    {
        _current.bindings[hwid].name = getNextMacroBindingName(_current);
    }

    _current.bindings[hwid].parameters.push_back({
        .row = row,
        .block = block,
        .min = 0.f,
        .max = 1.f,
        .parameterSymbol = ":bypass",
        .meta = {
            .block = blockdata,
            .parameterIndex = 0,
            .isBypass = true,
        }
    });
    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::addBlockParameterBinding(const uint8_t hwid,
                                             const uint8_t row,
                                             const uint8_t block,
                                             const uint8_t paramIndex)
{
    mod_log_debug("addBlockParameterBinding(%u, %u, %u, %u)", hwid, row, block, paramIndex);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(paramIndex < blockdata.parameters.size(), false);

    Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol), false);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedInBindings) == 0, false);
    assert_return(paramdata.meta.hwbinding == UINT8_MAX, false);

    paramdata.meta.hwbinding = hwid;

   #ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
    if (kBindingActuatorParamChangesNotSaved[hwid])
    {
        setParamChangesNotSavedToPreset(blockdata, paramIndex, true);
    }
   #endif

    const size_t numBindings = _current.bindings[hwid].parameters.size();
    if (numBindings == 0)
    {
       #ifdef _DARKGLASS_DEVICE_PABLITO
        _current.bindings[hwid].name = blockdata.meta.abbreviation + " " + (!paramdata.meta.shortname.empty() ? paramdata.meta.shortname : paramdata.meta.name);
       #else
        _current.bindings[hwid].name = paramdata.meta.name;
       #endif
        _current.bindings[hwid].value = normalized(paramdata.meta, paramdata.value);
    }
    else if (numBindings == 1)
    {
        _current.bindings[hwid].name = getNextMacroBindingName(_current);
    }

    _current.bindings[hwid].parameters.push_back({
        .row = row,
        .block = block,
        .min = paramdata.meta.min,
        .max = paramdata.meta.max,
        .parameterSymbol = paramdata.symbol,
        .meta = {
            .block = blockdata,
            .parameterIndex = paramIndex,
           #ifndef _DARKGLASS_DEVICE_PABLITO
            .isBypassParameter = false,
           #endif
            .parameter = paramdata,
        },
    });
    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::addBlockParameterBinding(const uint8_t hwid,
                                             const uint8_t row,
                                             const uint8_t block,
                                             const char* const symbol)
{
    mod_log_debug("addBlockParameterBinding(%u, %u, %u, %s)", hwid, row, block, symbol);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(symbol != nullptr && *symbol != '\0');

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);

    uint8_t paramIndex;
    try {
        paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
    } catch (...) {
        mod_log_warn("addBlockParameterBinding(): parameter with '%s' symbol does not exist in plugin", symbol);
        return false;
    }

    return addBlockParameterBinding(hwid, row, block, paramIndex);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::editBlockBinding(const uint8_t hwid, const uint8_t row, const uint8_t block, const bool inverted)
{
    mod_log_debug("editBlockBinding(%u, %u, %u, %s)", hwid, row, block, bool2str(inverted));
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(blockdata.meta.enable.hwbinding != UINT8_MAX, false);

    std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);
    for (ParameterBindingIterator it = bindings.begin(), end = bindings.end(); it != end; ++it)
    {
        if (it->row != row)
            continue;
        if (it->block != block)
            continue;
        if (! it->meta.isBypass)
            continue;

        it->min = inverted ? 1.f : 0.f;
        it->max = inverted ? 0.f : 1.f;
        _current.dirty = true;
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::editBlockParameterBinding(const uint8_t hwid,
                                              const uint8_t row,
                                              const uint8_t block,
                                              const uint8_t paramIndex,
                                              const float min,
                                              const float max)
{
    mod_log_debug("editBlockParameterBinding(%u, %u, %u, %u, %f, %f)", hwid, row, block, paramIndex, min, max);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(paramIndex < blockdata.parameters.size(), false);

    Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol), false);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedInBindings) == 0, false);
    assert_return(paramdata.meta.hwbinding != UINT8_MAX, false);

    std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);
    for (ParameterBindingIterator it = bindings.begin(), end = bindings.end(); it != end; ++it)
    {
        if (it->row != row)
            continue;
        if (it->block != block)
            continue;
        if (it->meta.isBypass)
            continue;
        if (it->meta.parameterIndex != paramIndex)
            continue;

        it->min = min;
        it->max = max;
        _current.dirty = true;
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::editBlockParameterBinding(const uint8_t hwid,
                                              const uint8_t row,
                                              const uint8_t block,
                                              const char* const symbol,
                                              const float min,
                                              const float max)
{
    mod_log_debug("editBlockParameterBinding(%u, %u, %u, %s, %f, %f)", hwid, row, block, symbol, min, max);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(symbol != nullptr && *symbol != '\0');

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);

    uint8_t paramIndex;
    try {
        paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
    } catch (...) {
        mod_log_warn("editBlockParameterBinding(): parameter with '%s' symbol does not exist in plugin", symbol);
        return false;
    }

    return editBlockParameterBinding(hwid, row, block, paramIndex, min, max);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::removeBindings(const uint8_t hwid)
{
    mod_log_debug("removeBindings(%u)", hwid);
    assert(hwid < NUM_BINDING_ACTUATORS);

    if (_current.bindings[hwid].parameters.empty())
        return false;

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        ChainRow& chaindata(_current.chains[row]);

        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            Block& blockdata(chaindata.blocks[bl]);
            if (isNullBlock(blockdata))
                continue;

            if (blockdata.meta.enable.hwbinding == hwid)
            {
                blockdata.meta.enable.hwbinding = UINT8_MAX;
                blockdata.meta.enable.changesNotSavedToPreset = false;
            }

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;

                if (paramdata.meta.hwbinding == hwid)
                {
                    paramdata.meta.hwbinding = UINT8_MAX;
                    paramdata.meta.flags &= ~Lv2ParameterChangesNotSavedToPreset;
                }
            }
        }
    }

    _current.bindings[hwid].parameters.clear();
    _current.bindings[hwid].name.clear();
    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::removeBlockBinding(const uint8_t hwid, const uint8_t row, const uint8_t block)
{
    mod_log_debug("removeBlockBinding(%u, %u, %u)", hwid, row, block);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(blockdata.meta.enable.hwbinding != UINT8_MAX, false);

    blockdata.meta.enable.hwbinding = UINT8_MAX;
    blockdata.meta.enable.changesNotSavedToPreset = false;

    std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);
    for (ParameterBindingIteratorConst it = bindings.cbegin(), end = bindings.cend(); it != end; ++it)
    {
        if (it->row != row)
            continue;
        if (it->block != block)
            continue;
        if (! it->meta.isBypass)
            continue;

        bindings.erase(it);

        if (bindings.empty())
            _current.bindings[hwid].name.clear();

        _current.dirty = true;
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::removeBlockParameterBinding(const uint8_t hwid,
                                                const uint8_t row,
                                                const uint8_t block,
                                                const uint8_t paramIndex)
{
    mod_log_debug("removeBlockParameterBinding(%u, %u, %u, %u)", hwid, row, block, paramIndex);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(paramIndex < blockdata.parameters.size(), false);

    Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol), false);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedInBindings) == 0, false);
    assert_return(paramdata.meta.hwbinding != UINT8_MAX, false);

    paramdata.meta.hwbinding = UINT8_MAX;
    paramdata.meta.flags &= ~Lv2ParameterChangesNotSavedToPreset;

    std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);
    for (ParameterBindingIteratorConst it = bindings.cbegin(), end = bindings.cend(); it != end; ++it)
    {
        if (it->row != row)
            continue;
        if (it->block != block)
            continue;
        if (it->meta.isBypass)
            continue;
        if (it->meta.parameterIndex != paramIndex)
            continue;

        bindings.erase(it);

        if (bindings.empty())
            _current.bindings[hwid].name.clear();

        _current.dirty = true;
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::removeBlockParameterBinding(const uint8_t hwid,
                                                const uint8_t row,
                                                const uint8_t block,
                                                const char* const symbol)
{
    mod_log_debug("removeBlockParameterBinding(%u, %u, %u, %s)", hwid, row, block, symbol);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(symbol != nullptr && *symbol != '\0');

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);

    uint8_t paramIndex;
    try {
        paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
    } catch (...) {
        mod_log_warn("removeBlockParameterBinding(): parameter with '%s' symbol does not exist in plugin", symbol);
        return false;
    }

    return removeBlockParameterBinding(hwid, row, block, paramIndex);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::renameBinding(const uint8_t hwid, const char* const name)
{
    mod_log_debug("renameBinding(%u, \"%s\")", hwid, name);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(name != nullptr);

    if (_current.bindings[hwid].name == name)
        return false;

    _current.bindings[hwid].name = name;
    _current.dirty = true;
    return true;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::replaceBlockBinding(const uint8_t hwid,
                                        const uint8_t row,
                                        const uint8_t block,
                                        const uint8_t rowB,
                                        const uint8_t blockB)
{
    mod_log_debug("replaceBlockBinding(%u, %u, %u, %u, %u)", hwid, row, block, rowB, blockB);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(rowB < NUM_BLOCK_CHAIN_ROWS);
    assert(blockB < NUM_BLOCKS_PER_PRESET);

    if (row == rowB && block == blockB)
        return false;

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(blockdata.meta.enable.hwbinding != UINT8_MAX, false);

    Block& blockdataB(_current.chains[rowB].blocks[blockB]);
    assert_return(!isNullBlock(blockdataB), false);
    assert_return(blockdataB.meta.enable.hwbinding == UINT8_MAX, false);

    std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);
    for (ParameterBindingIterator it = bindings.begin(), end = bindings.end(); it != end; ++it)
    {
        if (it->row != row)
            continue;
        if (it->block != block)
            continue;
        if (! it->meta.isBypass)
            continue;

        const float min = it->min;
        const float max = it->max;

        it = bindings.erase(it);
        it = bindings.insert(it, {
            .row = rowB,
            .block = blockB,
            .min = min,
            .max = max,
            .parameterSymbol = ":bypass",
            .meta = {
                .block = blockdataB,
                .parameterIndex = 0,
                .isBypass = true,
            },
        });

        blockdata.meta.enable.hwbinding = UINT8_MAX;
        blockdataB.meta.enable.hwbinding = hwid;

       #ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
        if (kBindingActuatorParamChangesNotSaved[hwid])
        {
            setEnableChangesNotSavedToPreset(blockdata, false);
            setEnableChangesNotSavedToPreset(blockdataB, true);
        }
       #endif

        if (_current.bindings[hwid].name == blockdata.meta.name)
            _current.bindings[hwid].name = blockdataB.meta.name;

        if (bindings.size() == 1)
        {
            // update binding value to single matching binding
            _current.bindings[hwid].value = blockdataB.enabled ? 1.f : 0.f;
        }
        else
        {
            // update block to match binding macro
            enableBlock(rowB, blockB, _current.bindings[hwid].value > 0.5f, kSceneModeUpdate);
        }

        _current.dirty = true;
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::replaceBlockParameterBinding(const uint8_t hwid,
                                                 const uint8_t row,
                                                 const uint8_t block,
                                                 const uint8_t paramIndex,
                                                 const uint8_t rowB,
                                                 const uint8_t blockB,
                                                 const uint8_t paramIndexB)
{
    mod_log_debug("replaceBlockParameterBinding(%u, %u, %u, %u, %u, %u, %u)",
                  hwid, row, block, paramIndex, rowB, blockB, paramIndexB);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);
    assert(rowB < NUM_BLOCK_CHAIN_ROWS);
    assert(blockB < NUM_BLOCKS_PER_PRESET);
    assert(paramIndexB < MAX_PARAMS_PER_BLOCK);

    if (row == rowB && block == blockB && paramIndex == paramIndexB)
        return false;

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(paramIndex < blockdata.parameters.size(), false);

    Block& blockdataB(_current.chains[rowB].blocks[blockB]);
    assert_return(!isNullBlock(blockdataB), false);
    assert_return(paramIndexB < blockdataB.parameters.size(), false);

    Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol), false);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedInBindings) == 0, false);
    assert_return(paramdata.meta.hwbinding != UINT8_MAX, false);

    Parameter& paramdataB(blockdataB.parameters[paramIndexB]);
    assert_return(!isNullURI(paramdataB.symbol), false);
    assert_return((paramdataB.meta.flags & Lv2ParameterNotAllowedInBindings) == 0, false);
    assert_return(paramdataB.meta.hwbinding == UINT8_MAX, false);

    std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);
    for (ParameterBindingIterator it = bindings.begin(), end = bindings.end(); it != end; ++it)
    {
        if (it->row != row)
            continue;
        if (it->block != block)
            continue;
        if (it->meta.parameterIndex != paramIndex)
            continue;

        it = bindings.erase(it);
        it = bindings.insert(it, {
            .row = rowB,
            .block = blockB,
            .min = paramdataB.meta.min,
            .max = paramdataB.meta.max,
            .parameterSymbol = paramdataB.symbol,
            .meta = {
                .block = blockdataB,
                .parameterIndex = paramIndexB,
               #ifndef _DARKGLASS_DEVICE_PABLITO
                .isBypassParameter = false,
               #endif
                .parameter = paramdataB,
            },
        });

        paramdata.meta.hwbinding = UINT8_MAX;
        paramdataB.meta.hwbinding = hwid;

       #ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
        if (kBindingActuatorParamChangesNotSaved[hwid])
        {
            setParamChangesNotSavedToPreset(blockdata, paramIndex, false);
            setParamChangesNotSavedToPreset(blockdataB, paramIndexB, true);
        }
       #endif

        if (_current.bindings[hwid].name == paramdata.meta.name)
            _current.bindings[hwid].name = paramdataB.meta.name;

        if (bindings.size() == 1)
        {
            // update binding value to single matching binding
            _current.bindings[hwid].value = normalized(paramdataB.meta, paramdataB.value);
        }
        else
        {
            // update parameter value to match binding macro
            const float value = unnormalized(paramdataB.meta, _current.bindings[hwid].value);
            setBlockParameter(rowB, blockB, paramIndexB, value, kSceneModeUpdate);
        }

        _current.dirty = true;
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::replaceBlockParameterBinding(const uint8_t hwid,
                                                 const uint8_t row,
                                                 const uint8_t block,
                                                 const char* const symbol,
                                                 const uint8_t rowB,
                                                 const uint8_t blockB,
                                                 const char* const symbolB)
{
    mod_log_debug("replaceBlockParameterBinding(%u, %u, %u, %s, %u, %u, %s)",
                  hwid, row, block, symbol, rowB, blockB, symbolB);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(symbol != nullptr && *symbol != '\0');
    assert(rowB < NUM_BLOCK_CHAIN_ROWS);
    assert(blockB < NUM_BLOCKS_PER_PRESET);
    assert(symbolB != nullptr && *symbolB != '\0');

    if (row == rowB && block == blockB && std::strcmp(symbol, symbolB) == 0)
        return false;

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);

    Block& blockdataB(_current.chains[rowB].blocks[blockB]);
    assert_return(!isNullBlock(blockdataB), false);

    uint8_t paramIndex, paramIndexB;
    try {
        paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
    } catch (...) {
        mod_log_warn("replaceBlockParameterBinding(): parameter with '%s' symbol does not exist in plugin", symbol);
        return false;
    }
    try {
        paramIndexB = blockdataB.parameterSymbolToIndexMap[symbolB];
    } catch (...) {
        mod_log_warn("replaceBlockParameterBinding(): parameter with '%s' symbol does not exist in plugin", symbolB);
        return false;
    }

    return replaceBlockParameterBinding(hwid, row, block, paramIndex, rowB, blockB, paramIndexB);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::reorderBlockBinding(const uint8_t hwid, const uint8_t dest)
{
    mod_log_debug("reorderBlockBinding(%u, %u)", hwid, dest);
    assert(hwid < NUM_BINDING_ACTUATORS);
    assert(dest < NUM_BINDING_ACTUATORS);

    if (hwid == dest)
    {
        mod_log_warn("reorderBlockBinding(%u, %u): hwid == dest, rejected", hwid, dest);
        return false;
    }

    const auto swapBindingHwId = [=](const uint8_t hwidA, const uint8_t hwidB)
    {
        std::swap(_current.bindings[hwidA], _current.bindings[hwidB]);

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            ChainRow& chaindata(_current.chains[row]);

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                Block& blockdata(chaindata.blocks[bl]);
                if (isNullBlock(blockdata))
                    continue;

                if (blockdata.meta.enable.hwbinding == hwidA)
                    blockdata.meta.enable.hwbinding = hwidB;
                else if (blockdata.meta.enable.hwbinding == hwidB)
                    blockdata.meta.enable.hwbinding = hwidA;

                for (Parameter& paramdata : blockdata.parameters)
                {
                    if (isNullURI(paramdata.symbol))
                        break;

                    if (paramdata.meta.hwbinding == hwidA)
                        paramdata.meta.hwbinding = hwidB;
                    else if (paramdata.meta.hwbinding == hwidB)
                        paramdata.meta.hwbinding = hwidA;
                }
            }
        }
    };

    // moving hwid backwards to the left
    // a b c d e! f
    // a b c e! d f
    // a b e! c d f
    // a e! b c d f
    if (hwid > dest)
    {
        for (int i = hwid; i > dest; --i)
            swapBindingHwId(i, i - 1);
    }

    // moving hwid forward to the right
    // a b! c d e f
    // a c b! d e f
    // a c d b! e f
    // a c d e b! f
    else
    {
        for (int i = hwid; i < dest; ++i)
            swapBindingHwId(i, i + 1);
    }

    _current.dirty = true;
    return true;
}

void HostConnector::setBindingValue(const uint8_t hwid,
                                    const double value,
                                    const SceneMode sceneMode,
                                    const bool updateBindings)
{
    mod_log_debug("setBindingValue(%u, %f, %s, %s)", hwid, value, SceneMode2Str(sceneMode), bool2str(updateBindings));
    assert(hwid < NUM_BINDING_ACTUATORS);

    Bindings& bindings(_current.bindings[hwid]);
    bindings.value = value;

    if (! updateBindings)
        return;

    if (const std::list<ParameterBinding>& parambindings(bindings.parameters); ! parambindings.empty())
    {
        for (ParameterBindingIteratorConst it = parambindings.cbegin(), end = parambindings.cend(); it != end; ++it)
        {
            const uint8_t row = it->row;
            const uint8_t block = it->block;
            float min = it->min;
            float max = it->max;

            if (it->meta.isBypass)
            {
                const bool enabled = min > max ? value < 0.5 : value >= 0.5;
                enableBlock(row, block, enabled, sceneMode);
            }
            else
            {
                const uint8_t paramIndex = it->meta.parameterIndex;
                const uint32_t paramFlags = _current.chains[row].blocks[block].parameters[paramIndex].meta.flags;
                float paramValue;

                if ((paramFlags & Lv2ParameterToggled) != 0)
                {
                    paramValue = value >= 0.5 ? max : min;
                }
                else
                {
                    double bvalue;
                    if (min > max)
                    {
                        bvalue = 1.0 - value;
                        std::swap(min, max);
                    }
                    else
                    {
                        bvalue = value;
                    }

                    paramValue = unnormalized<double>(bvalue, min, max);

                    if ((paramFlags & Lv2ParameterInteger) != 0)
                        paramValue = std::rint(paramValue);
                }

                setBlockParameter(row, block, paramIndex, paramValue, sceneMode);
            }
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::pollHostUpdates()
{
    assert(_callback != nullptr);

    _host.poll_feedback();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::requestHostUpdates()
{
    _host.output_data_ready();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::waitAudioCycle()
{
    _host.wait_audio_cycle();
}

// --------------------------------------------------------------------------------------------------------------------

std::string HostConnector::serializeCurrentPreset() const
{
    nlohmann::json j;
    jsonPresetSave(_current, j);

    // from Current
    j["defaultScene"] = _current.defaultScene;
    j["dirty"] = _current.dirty;
    j["numLoadedPlugins"] = _current.numLoadedPlugins;
    j["preset"] = _current.preset;

    // from Preset, not saved to json file
    j["filename"] = _current.filename;

    // extended chains
    {
        nlohmann::json& jchains = j["chains"];

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            const ChainRow& chaindata(_current.chains[row]);

            const std::string rowkey = std::to_string(row + 1);

            if (! jchains.contains(rowkey))
                jchains[rowkey] = nlohmann::json::object({
                    { "blocks", nlohmann::json::object({}) },
                });

            nlohmann::json& jchain = jchains[rowkey];

            jchain["capture1"] = chaindata.capture[0];
            jchain["capture2"] = chaindata.capture[1];
            jchain["playback1"] = chaindata.playback[0];
            jchain["playback2"] = chaindata.playback[1];
            jchain["captureId1"] = instanceIdToInt(chaindata.captureId[0]);
            jchain["captureId2"] = instanceIdToInt(chaindata.captureId[1]);
            jchain["playbackId1"] = instanceIdToInt(chaindata.playbackId[0]);
            jchain["playbackId2"] = instanceIdToInt(chaindata.playbackId[1]);
        }
    }

    // instance mapping
    {
        const HostInstanceMapper::PresetsMapping& mapping = _mapper.serialize();

        nlohmann::json& instanceMap = j["hostInstanceMap"] = nlohmann::json::object({});

        for (uint8_t pr = 0; pr < NUM_PRESETS_PER_BANK; ++pr)
        {
            nlohmann::json& instanceMapPreset = instanceMap[std::to_string(pr + 1)] = nlohmann::json::object({});

            for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
            {
                nlohmann::json& instanceMapRow = instanceMapPreset[std::to_string(row + 1)] = nlohmann::json::object({});

                for (uint8_t block = 0; block < NUM_BLOCKS_PER_PRESET; ++block)
                {
                    const HostBlockPair& hbp = mapping[pr][row * NUM_BLOCKS_PER_PRESET + block];
                    nlohmann::json& instanceMapBlock = instanceMapRow[std::to_string(block + 1)] = nlohmann::json::object({});

                    if (hbp.id == kMaxHostInstances)
                    {
                        instanceMapBlock["id"] = -1;
                        instanceMapBlock["pair"] = -1;
                        continue;
                    }

                    instanceMapBlock["id"] = static_cast<int>(hbp.id);
                    instanceMapBlock["pair"] = instanceIdToInt(hbp.pair);
                }
            }
        }
    }

    return j.dump(-1, ' ', false, nlohmann::detail::error_handler_t::replace);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::deserializeToCurrentPreset(const nlohmann::json& j)
{
    assert_return(j.contains("chains"), false);
    assert_return(j.contains("hostInstanceMap"), false);

    _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOffWithFadeOut);

    jsonPresetLoad(_current, j, false);

    // early boot was setup elsewhere
    _firstboot = false;

    // from Current
    _current.defaultScene = j["defaultScene"];
    _current.preset = j["preset"];
    _current.numLoadedPlugins = j["numLoadedPlugins"];
    _current.dirty = j["dirty"];

    // from Preset, not saved to json file
    _current.filename = j["filename"];

    // extended chains
    {
        const nlohmann::json& jchains = j["chains"];

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            const std::string rowkey = std::to_string(row + 1);
            assert_continue(jchains.contains(rowkey));

            const nlohmann::json& jchain = jchains[rowkey];

            ChainRow& chaindata(_current.chains[row]);

            chaindata.capture = {
                jchain["capture1"].get<std::string>(),
                jchain["capture2"].get<std::string>(),
            };
            chaindata.playback = {
                jchain["playback1"].get<std::string>(),
                jchain["playback2"].get<std::string>(),
            };
            chaindata.captureId = {
                instanceIdFromInt(jchain["captureId1"].get<int>()),
                instanceIdFromInt(jchain["captureId2"].get<int>()),
            };
            chaindata.playbackId = {
                instanceIdFromInt(jchain["playbackId1"].get<int>()),
                instanceIdFromInt(jchain["playbackId2"].get<int>()),
            };
        }
    }

    // instance mapping
    _mapper.reset();

    // instance mapping
    bool hasCorrectMapping;
    {
        const nlohmann::json& instanceMap = j["hostInstanceMap"];
        HostInstanceMapper::PresetsMapping mapping;
        uint32_t numLoadedPlugins = 0;

        for (uint8_t pr = 0; pr < NUM_PRESETS_PER_BANK; ++pr)
        {
            const std::string prkey = std::to_string(pr + 1);
            assert_continue(instanceMap.contains(prkey));
            const nlohmann::json& instanceMapPreset = instanceMap[prkey];

            for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
            {
                const std::string rowkey = std::to_string(row + 1);
                assert_continue(instanceMapPreset.contains(rowkey));
                const nlohmann::json& instanceMapRow = instanceMapPreset[rowkey];

                for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                {
                    const std::string blkey = std::to_string(bl + 1);
                    assert_continue(instanceMapRow.contains(blkey));
                    const nlohmann::json& instanceMapBlock = instanceMapRow[blkey];
                    assert_continue(instanceMapBlock.contains("id"));
                    assert_continue(instanceMapBlock.contains("pair"));

                    const int id = instanceMapBlock["id"].get<int>();
                    const int pair = instanceMapBlock["pair"].get<int>();
                    assert_continue(id == -1 || id < kMaxHostInstances);
                    assert_continue(pair == -1 || pair < kMaxHostInstances);

                    mapping[pr][row * NUM_BLOCKS_PER_PRESET + bl] = {
                        instanceIdFromInt(id),
                        id >= 0 ? instanceIdFromInt(pair) : kMaxHostInstances,
                    };

                    if (_current.preset == pr && id >= 0)
                        ++numLoadedPlugins;
                }
            }
        }

        hasCorrectMapping = _current.numLoadedPlugins == numLoadedPlugins;

        if (hasCorrectMapping)
        {
            _mapper.deserialize(std::move(mapping));
            _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOnWithFadeIn);
        }
        else
        {
            mod_log_warn("mismatch numLoadedPlugins preset %u vs real %u", _current.numLoadedPlugins, numLoadedPlugins);
        }
    }

    return hasCorrectMapping;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::deserializeToCurrentPreset(const char* const state)
{
    nlohmann::json j;

    try {
        j = nlohmann::json::parse(state);
    } catch (const std::exception& e) {
        mod_log_warn("failed to parse state: %s", e.what());
        return false;
    } catch (...) {
        mod_log_warn("failed to parse state: unknown exception");
        return false;
    }

    try {
        return deserializeToCurrentPreset(j);
    } catch (const std::exception& e) {
        mod_log_warn("failed to deserialize state: %s", e.what());
        return false;
    } catch (...) {
        mod_log_warn("failed to deserialize state: unknown exception");
        return false;
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::enableCpuLoadUpdates(const bool enable)
{
    _host.feature_enable(Host::kFeatureCpuLoad, enable ? 1 : 0);
}

float HostConnector::getAverageCpuLoad()
{
    return _host.cpu_load();
}

float HostConnector::getMaximumCpuLoad()
{
    return _host.max_cpu_load();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setBlockParameter(const uint8_t row,
                                      const uint8_t block,
                                      const uint8_t paramIndex,
                                      const float value,
                                      const SceneMode sceneMode)
{
    mod_log_debug("setBlockParameter(%u, %u, %u, %f, %d:%s)",
                  row, block, paramIndex, value, sceneMode, SceneMode2Str(sceneMode));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata),);
    assert_return(paramIndex < blockdata.parameters.size(),);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances,);

    Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol),);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) == 0,);
    assert_return(paramdata.meta.state != Lv2ParameterStateBlocked,);

    if ((paramdata.meta.flags & Lv2ParameterChangesNotSavedToPreset) == 0)
        _current.dirty = true;

    if ((paramdata.meta.flags & Lv2ParameterNotAllowedInScenes) == 0)
    {
        switch (sceneMode)
        {
        case kSceneModeActivate:
            if ((paramdata.meta.flags & Lv2ParameterInScene) == 0)
            {
                ++blockdata.meta.numParametersInScenes;
                paramdata.meta.flags |= Lv2ParameterInScene;

                // set original value for all other scenes
                for (uint8_t scene = 0; scene < NUM_SCENES_PER_PRESET; ++scene)
                {
                    if (_current.scene == scene)
                        continue;
                    paramdata.scenes.values[scene] = paramdata.value;
                    paramdata.scenes.lastSavedValues[scene] = paramdata.value;
                }
            }
            // set new value for current scene
            paramdata.scenes.values[_current.scene] = value;
            paramdata.scenes.lastSavedValues[_current.scene] = value;
            assert(paramdata.meta.tempSceneState == kTemporarySceneNone);
            break;

        case kSceneModeActivateTemporarily:
            if ((paramdata.meta.flags & Lv2ParameterInScene) == 0)
            {
                ++blockdata.meta.numParametersInScenes;
                paramdata.meta.flags |= Lv2ParameterInScene;

                // set original value for all other scenes
                for (uint8_t scene = 0; scene < NUM_SCENES_PER_PRESET; ++scene)
                {
                    if (_current.scene == scene)
                        continue;
                    paramdata.scenes.values[scene] = paramdata.value;
                }

                assert(paramdata.meta.tempSceneState != kTemporarySceneActivate);
                paramdata.meta.tempSceneState = paramdata.meta.tempSceneState == kTemporarySceneNone
                                              ? kTemporarySceneActivate
                                              : kTemporarySceneNone;
            }
            // set new value for current scene
            paramdata.scenes.values[_current.scene] = value;
            break;

        case kSceneModeClear:
            if ((paramdata.meta.flags & Lv2ParameterInScene) != 0)
            {
                --blockdata.meta.numParametersInScenes;
                paramdata.meta.flags &= ~Lv2ParameterInScene;
            }
            // paramdata.scenes.values.fill(value);
            // paramdata.scenes.lastSavedValues.fill(value);
            assert(paramdata.meta.tempSceneState == kTemporarySceneNone);
            break;

        case kSceneModeClearTemporarily:
            if ((paramdata.meta.flags & Lv2ParameterInScene) != 0)
            {
                --blockdata.meta.numParametersInScenes;
                paramdata.meta.flags &= ~Lv2ParameterInScene;

                assert(paramdata.meta.tempSceneState != kTemporarySceneClear);
                paramdata.meta.tempSceneState = paramdata.meta.tempSceneState == kTemporarySceneNone
                                              ? kTemporarySceneClear
                                              : kTemporarySceneNone;
            }
            // paramdata.scenes.values.fill(value);
            break;

        case kSceneModeUpdate:
            if ((paramdata.meta.flags & Lv2ParameterInScene) != 0)
            // {
            //     paramdata.scenes.values.fill(value);
            //     paramdata.scenes.lastSavedValues.fill(value);
            // }
            // else
            {
                paramdata.scenes.values[_current.scene] = value;
                paramdata.scenes.lastSavedValues[_current.scene] = value;
            }
            assert(paramdata.meta.tempSceneState == kTemporarySceneNone);
            break;

        case kSceneModeUpdateTemporarily:
            if ((paramdata.meta.flags & Lv2ParameterInScene) != 0)
            //     paramdata.scenes.values.fill(value);
            // else
                paramdata.scenes.values[_current.scene] = value;
            break;
        }

        if ((paramdata.meta.flags & Lv2ParameterInScene) != 0 && paramdata.meta.tempSceneState == kTemporarySceneNone)
            _current.scenes[_current.scene].state = kSceneInUse;

        if (paramdata.meta.hwbinding != UINT8_MAX)
        {
            Bindings& bindings(_current.bindings[paramdata.meta.hwbinding]);
            assert(!bindings.parameters.empty());

            ParameterBinding& binding = bindings.parameters.front();

            if (bindings.parameters.size() == 1 &&
                (binding.row == row && binding.block == block && binding.parameterSymbol == paramdata.symbol))
            {
                if (binding.min < binding.max)
                    bindings.value = normalized(value, binding.min, binding.max);
                else
                    bindings.value = 1.f - normalized(value, binding.max, binding.min);
            }
        }
    }

    paramdata.value = value;

    if (hbp.pair != kMaxHostInstances)
    {
        const int16_t instances[2] = { static_cast<int16_t>(hbp.id), static_cast<int16_t>(hbp.pair) };
        _host.multi_param_set(paramdata.symbol.c_str(), value, 2, instances);
    }
    else
    {
        _host.param_set(hbp.id, paramdata.symbol.c_str(), value);
    }
}


// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setBlockParameter(const uint8_t row,
                                      const uint8_t block,
                                      const char* const symbol,
                                      const float value,
                                      const SceneMode sceneMode)
{
    mod_log_debug("setBlockParameter(%u, %u, %s, %f, %d:%s)",
                  row, block, symbol, value, sceneMode, SceneMode2Str(sceneMode));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(symbol != nullptr && *symbol != '\0');

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata),);

    uint8_t paramIndex;
    try {
        paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
    } catch (...) {
        mod_log_warn("setBlockParameter(): parameter with '%s' symbol does not exist in plugin", symbol);
        return;
    }

    setBlockParameter(row, block, paramIndex, value, sceneMode);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setBlockQuickpot(const uint8_t row, const uint8_t block, const uint8_t paramIndex)
{
    mod_log_debug("setBlockQuickpot(%u, %u, %u)", row, block, paramIndex);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata),);
    assert_return(paramIndex < blockdata.parameters.size(),);

    const Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol),);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedInQuickPot) == 0,);

    blockdata.quickpotSymbol = paramdata.symbol;
    blockdata.meta.quickpotIndex = paramIndex;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setBlockQuickpot(const uint8_t row, const uint8_t block, const char* const symbol)
{
    mod_log_debug("setBlockQuickpot(%u, %u, %s)", row, block, symbol);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(symbol != nullptr && *symbol != '\0');

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata),);

    uint8_t paramIndex;
    try {
        paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
    } catch (...) {
        mod_log_warn("setBlockQuickpot(): parameter with '%s' symbol does not exist in plugin", symbol);
        return;
    }

    const Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return((paramdata.meta.flags & Lv2ParameterNotAllowedInQuickPot) == 0,);

    blockdata.quickpotSymbol = symbol;
    blockdata.meta.quickpotIndex = paramIndex;
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::monitorBlockOutputParameter(const uint8_t row,
                                                const uint8_t block,
                                                const uint8_t paramIndex,
                                                const bool enable)
{
    mod_log_debug("monitorBlockOutputParameter(%u, %u, %u, %s)", row, block, paramIndex, bool2str(enable));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(paramIndex < MAX_PARAMS_PER_BLOCK);

    const Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata), false);
    assert_return(paramIndex < blockdata.parameters.size(), false);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances, false);

    const Parameter& paramdata(blockdata.parameters[paramIndex]);
    assert_return(!isNullURI(paramdata.symbol), false);
    assert_return((paramdata.meta.flags & Lv2PortIsOutput) != 0, false);

    return _host.monitor_output(hbp.id, paramdata.symbol.c_str(), enable);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::setBeatsPerBar(const double beatsPerBar)
{
    mod_log_debug("setBeatsPerBar(%f)", beatsPerBar);
    assert(beatsPerBar >= 1 && beatsPerBar <= 16);

    return _host.set_bpb(beatsPerBar);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::setBeatsPerMinute(const double beatsPerMinute)
{
    mod_log_debug("setBeatsPerMinute(%f)", beatsPerMinute);
    assert(beatsPerMinute >= 20 && beatsPerMinute <= 300);

    return _host.set_bpm(beatsPerMinute);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::transport(const bool rolling, const double beatsPerBar, const double beatsPerMinute)
{
    mod_log_debug("transport(%s, %f, %f)", bool2str(rolling), beatsPerBar, beatsPerMinute);
    assert(beatsPerBar >= 1 && beatsPerBar <= 16);
    assert(beatsPerMinute >= 20 && beatsPerMinute <= 280);

    return _host.transport(rolling, beatsPerBar, beatsPerMinute);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::enableTool(const uint8_t toolIndex, const char* const uri, const bool prerun)
{
    mod_log_debug("enableTool(%u, \"%s\")", toolIndex, uri);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);

    const uint16_t instance = MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex;

    if (isNullURI(uri))
        return _host.remove(instance);

    if (prerun)
    {
        return (
            _host.preload(uri, instance) &&
            _host.pre_run(instance, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, 0, nullptr) &&
            _host.activate(instance, true)
        );
    }

    return _host.add(uri, instance);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::bypassTool(const uint8_t toolIndex, const bool bypass)
{
    mod_log_debug("bypassTool(%u, %s)", toolIndex, bool2str(bypass));
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);

    return _host.bypass(MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, bypass);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::connectToolAudioInput(const uint8_t toolIndex,
                                          const char* const symbol,
                                          const char* const jackPort,
                                          const bool safe)
{
    mod_log_debug("connectToolAudioInput(%u, \"%s\", \"%s\", %s)", toolIndex, symbol, jackPort, bool2str(safe));
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');
    assert(jackPort != nullptr && *jackPort != '\0');

    _host.connect(jackPort,
                  format(MOD_HOST_EFFECT_PREFIX "%d:%s", MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, symbol).c_str(),
                  safe);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::connectToolAudioOutput(const uint8_t toolIndex,
                                           const char* const symbol,
                                           const char* const jackPort)
{
    mod_log_debug("connectToolAudioOutput(%u, \"%s\", \"%s\")", toolIndex, symbol, jackPort);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');
    assert(jackPort != nullptr && *jackPort != '\0');

    _host.connect(format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                         MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                         symbol).c_str(), jackPort);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::connectTool2Tool(const uint8_t toolAIndex,
                                     const char* const toolAOutSymbol,
                                     const uint8_t toolBIndex, 
                                     const char* const toolBInSymbol)
{
    mod_log_debug("connectTool2Tool(%u, \"%s\", %u, \"%s\")", toolAIndex, toolAOutSymbol, toolBIndex, toolBInSymbol);
    assert(toolAIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolBIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolAOutSymbol != nullptr && *toolAOutSymbol != '\0');
    assert(toolBInSymbol != nullptr && *toolBInSymbol != '\0');

    _host.connect(format(MOD_HOST_EFFECT_PREFIX "%d:%s", MAX_MOD_HOST_PLUGIN_INSTANCES + toolAIndex, toolAOutSymbol).c_str(), 
                  format(MOD_HOST_EFFECT_PREFIX "%d:%s", MAX_MOD_HOST_PLUGIN_INSTANCES + toolBIndex, toolBInSymbol).c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::connectBlock2Tool(const uint8_t row,
                                      const uint8_t block,
                                      const uint8_t toolIndex,
                                      const char* const toolInSymbolL,
                                      const char* const toolInSymbolR,
                                      const char* const toolInSymbolSidechainL,
                                      const char* const toolInSymbolSidechainR)
{
    mod_log_debug("connectBlock2Tool(%u, %u, %u, \"%s\", \"%s\", \"%s\", \"%s\")",
                  row, block, toolIndex, toolInSymbolL, toolInSymbolR, toolInSymbolSidechainL, toolInSymbolSidechainR);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(toolInSymbolL != nullptr && *toolInSymbolL != '\0');

    const bool toolStereoIn = toolInSymbolR != nullptr && *toolInSymbolR != '\0';

    const Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(blockdata.plugin != nullptr,);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances,);

    // collect non-sidechain audio ports from block
    std::vector<std::string> ports;
    ports.reserve(2);

    constexpr uint32_t testFlags = Lv2PortIsAudio|Lv2PortIsOutput|Lv2PortIsSidechain;
    for (const Lv2Port& port : blockdata.plugin->ports)
    {
        if ((port.flags & testFlags) != (Lv2PortIsAudio|Lv2PortIsOutput))
            continue;

        ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str()));

        if (hbp.pair != kMaxHostInstances)
        {
            ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str()));
            break;
        }
    }

    assert_return(!ports.empty(),);

    // connect mono
    _host.connect(ports[0].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                           MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                           toolInSymbolL).c_str());

    if (ports.size() == 2)
    {
        if (toolStereoIn)
            // stereo
            _host.connect(ports[1].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                                   MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                                   toolInSymbolR).c_str());
        else 
            // stereo to mono
            _host.connect(ports[1].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                                   MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                                   toolInSymbolL).c_str());
    }
    else if (ports.size() == 1 && toolStereoIn)
    {
        // mono to both stereo inputs
        _host.connect(ports[0].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                               MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                               toolInSymbolR).c_str());
    }

    // collect sidechain audio ports from block
    ports.clear();
    for (const Lv2Port& port : blockdata.plugin->ports)
    {
        if ((port.flags & testFlags) != (Lv2PortIsAudio|Lv2PortIsOutput|Lv2PortIsSidechain))
            continue;

        ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str()));

        if (hbp.pair != kMaxHostInstances)
        {
            ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str()));
            break;
        }
    }

    if (ports.empty())
        return;

    // connect mono
    if (toolInSymbolSidechainL != nullptr && *toolInSymbolSidechainL != '\0')
        _host.connect(ports[0].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                               MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                               toolInSymbolSidechainL).c_str());

    // connect stereo, if relevant
    if (ports.size() == 2 && toolInSymbolSidechainR != nullptr && *toolInSymbolSidechainR != '\0')
        _host.connect(ports[1].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                               MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                               toolInSymbolSidechainR).c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::connectBlockAudioInput2Tool(const uint8_t row,
                                                const uint8_t block,
                                                const uint8_t toolIndex,
                                                const char* const toolInSymbolL,
                                                const char* const toolInSymbolR,
                                                const char* const toolInSymbolSidechainL,
                                                const char* const toolInSymbolSidechainR)
{
    mod_log_debug("connectBlockAudioInput2Tool(%u, %u, %u, \"%s\", \"%s\", \"%s\", \"%s\")",
                  row, block, toolIndex, toolInSymbolL, toolInSymbolR, toolInSymbolSidechainL, toolInSymbolSidechainR);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(toolInSymbolL != nullptr && *toolInSymbolL != '\0');

    const Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(blockdata.plugin != nullptr,);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances,);

    // collect non-sidechain audio ports from block
    std::vector<std::string> ports;
    ports.reserve(2);

    constexpr uint32_t testFlags = Lv2PortIsAudio|Lv2PortIsOutput|Lv2PortIsSidechain;
    for (const Lv2Port& port : blockdata.plugin->ports)
    {
        if ((port.flags & testFlags) != Lv2PortIsAudio)
            continue;

        ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str()));

        if (hbp.pair != kMaxHostInstances)
        {
            ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str()));
            break;
        }
    }

    assert_return(!ports.empty(),);

    // connect mono
    _host.connect_matching(
        ports[0].c_str(),
        format(MOD_HOST_EFFECT_PREFIX "%d:%s", MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, toolInSymbolL).c_str());

    // connect stereo, if relevant
    if (ports.size() == 2 && toolInSymbolR != nullptr && *toolInSymbolR != '\0')
        _host.connect_matching(ports[1].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                                        MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                                        toolInSymbolR).c_str());

    // collect sidechain audio ports from block
    ports.clear();
    for (const Lv2Port& port : blockdata.plugin->ports)
    {
        if ((port.flags & testFlags) != (Lv2PortIsAudio|Lv2PortIsSidechain))
            continue;

        ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str()));

        if (hbp.pair != kMaxHostInstances)
        {
            ports.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str()));
            break;
        }
    }

    if (ports.empty())
        return;

    // connect mono
    if (toolInSymbolSidechainL != nullptr && *toolInSymbolSidechainL != '\0')
        _host.connect_matching(ports[0].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                                        MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                                        toolInSymbolSidechainL).c_str());

    // connect stereo, if relevant
    if (ports.size() == 2 && toolInSymbolSidechainR != nullptr && *toolInSymbolSidechainR != '\0')
        _host.connect_matching(ports[1].c_str(), format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                                        MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                                        toolInSymbolSidechainR).c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::connectJackPorts(const char* const jackPortA, const char* jackPortB)
{
    mod_log_debug("connectJackPorts(\"%s\", \"%s\")", jackPortA, jackPortB);
    assert(jackPortA != nullptr && *jackPortA != '\0');
    assert(jackPortB != nullptr && *jackPortB != '\0');

    _host.connect(jackPortA, jackPortB);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::disconnectToolAudioPort(const uint8_t toolIndex, const char* const symbol)
{
    mod_log_debug("disconnectToolAudioInput(%u, \"%s\")", toolIndex, symbol);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');

    _host.disconnect_all(format(MOD_HOST_EFFECT_PREFIX "%d:%s",
                                MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex,
                                symbol).c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::disconnectJackPort(const char* const jackPort)
{
    mod_log_debug("disconnectJackPort(\"%s\")", jackPort);
    assert(jackPort != nullptr && *jackPort != '\0');

    _host.disconnect_all(jackPort);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::mapToolParameterToMIDICC(const uint8_t toolIndex,
                                             const char* const symbol,
                                             const uint8_t channel,
                                             const uint8_t cc,
                                             const float minimum,
                                             const float maximum)
{
    mod_log_debug("mapToolParameterToMIDICC(%u, \"%s\", %u, %u, %f, %f)",
                  toolIndex, symbol, channel, cc, minimum, maximum);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');

    _host.midi_map(MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, symbol, channel, cc, minimum, maximum);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::unmapToolParameterFromMIDICC(uint8_t toolIndex, const char* symbol)
{
    mod_log_debug("unmapToolParameterFromMIDICC(%u, \"%s\")", toolIndex, symbol);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');

    _host.midi_unmap(MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, symbol);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setToolParameter(const uint8_t toolIndex, const char* const symbol, const float value)
{
    mod_log_debug("setToolParameter(%u, \"%s\", %f)", toolIndex, symbol, value);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');

    _host.param_set(MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, symbol, value);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setToolProperty(const uint8_t toolIndex, const char* const symbol, const char* const value)
{
    mod_log_debug("setToolProperty(%u, \"%s\", \"%s\")", toolIndex, symbol, value);
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');
    assert(value != nullptr);

    _host.patch_set(MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, symbol, value);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::monitorToolOutputParameter(const uint8_t toolIndex, const char* const symbol, const bool enable)
{
    mod_log_debug("monitorToolOutputParameter(%u, \"%s\", %s)", toolIndex, symbol, bool2str(enable));
    assert(toolIndex < MAX_MOD_HOST_TOOL_INSTANCES);
    assert(toolIndex != MOD_HOST_GLOBAL_EFFECT_ID_TOOL_INDEX);
    assert(symbol != nullptr && *symbol != '\0');

    _host.monitor_output(MAX_MOD_HOST_PLUGIN_INSTANCES + toolIndex, symbol, enable);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setBlockProperty(const uint8_t row,
                                     const uint8_t block,
                                     const uint8_t propIndex,
                                     const char* const value)
{
    mod_log_debug("setBlockProperty(%u, %u, %u, \"%s\")",
                  row, block, propIndex, value);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(propIndex < MAX_PARAMS_PER_BLOCK);
    assert(value != nullptr);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata),);
    assert_return(propIndex < blockdata.properties.size(),);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances,);

    Property& propdata(blockdata.properties[propIndex]);
    assert_return(!isNullURI(propdata.uri),);
    assert_return((propdata.meta.flags & Lv2PropertyNotAllowedToChange) == 0,);

    _current.dirty = true;

    propdata.value = value;

    hostPatchSetBlockPair(hbp, propdata);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setBlockProperty(const uint8_t row,
                                     const uint8_t block,
                                     const char* const uri,
                                     const char* const value)
{
    mod_log_debug("setBlockProperty(%u, %u, \"%s\", \"%s\")",
                  row, block, uri, value);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(uri != nullptr && *uri != '\0');
    assert(value != nullptr);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(!isNullBlock(blockdata),);

    uint8_t propIndex;
    try {
        propIndex = blockdata.propertyURIToIndexMap[uri];
    } catch (...) {
        mod_log_warn("setBlockProperty(): property with '%s' URI does not exist in plugin", uri);
        return;
    }

    setBlockProperty(row, block, propIndex, value);
}

// --------------------------------------------------------------------------------------------------------------------

#ifdef MOD_CONNECTOR_SERIALIZED_LV2_DATA
void HostConnector::addVirtualParamFromSerializedData(const char* const uri, const nlohmann::json& j)
{
    mod_log_debug("addVirtualParamFromSerializedData(%s, ...)", uri);

    std::vector<Lv2ScalePoint> scalePoints;
    const nlohmann::json& jscalePoints = j["scalePoints"];
    if (jscalePoints.is_array())
    {
        for (const nlohmann::json& jscalePoint : jscalePoints)
            scalePoints.push_back({
                .label = jscalePoint["label"].get<std::string>(),
                .value = jscalePoint["value"].get<float>(),
            });
    }

    Lv2Port port = {
        .symbol = j["symbol"].get<std::string>(),
        .name = j["name"].get<std::string>(),
        .shortname = j["shortname"].get<std::string>(),
        .flags = j["flags"].get<uint32_t>(),
        .designation = j["designation"].get<uint32_t>(),
        .def = j["def"].get<float>(),
        .min = j["min"].get<float>(),
        .max = j["max"].get<float>(),
        .unit = j["unit"].get<std::string>(),
        .scalePoints = scalePoints,
    };

    std::list<Lv2Port>& vparams = virtualParameters[uri];
    vparams.emplace_back(std::move(port));
}
#endif

// --------------------------------------------------------------------------------------------------------------------

#ifdef MOD_CONNECTOR_SERIALIZED_LV2_DATA
void HostConnector::addPluginFromSerializedData(const nlohmann::json& j)
{
    mod_log_debug("addPluginFromSerializedData(...)");

    _lv2world.addPluginFromSerializedData(j);
}
#endif

// --------------------------------------------------------------------------------------------------------------------

#ifdef MOD_CONNECTOR_SERIALIZED_LV2_DATA
void HostConnector::removePlugin(const char* const uri)
{
    mod_log_debug("removePlugin(\"%s\")", uri);
    assert(uri != nullptr && *uri != '\0');

    _lv2world.removePlugin(uri);
}
#endif

// --------------------------------------------------------------------------------------------------------------------

#ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
bool HostConnector::bundleAdd(const char* const path)
{
    mod_log_debug("bundleAdd(\"%s\")", path);
    assert(path != nullptr && *path != '\0');
    assert(path[std::strlen(path) - 1] == PATH_SEP_CHAR);

    return _lv2world.bundleAdd(path) && _host.bundle_add(path);
}
#endif

// --------------------------------------------------------------------------------------------------------------------

#ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
bool HostConnector::bundleRemove(const char* path)
{
    mod_log_debug("bundleRemove(\"%s\")", path);
    assert(path != nullptr && *path != '\0');
    assert(path[std::strlen(path) - 1] == PATH_SEP_CHAR);

    return _lv2world.bundleRemove(path) && _host.bundle_remove(path);
}
#endif

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectBlockToBlock(const uint8_t row, const uint8_t blockA, const uint8_t blockB)
{
    mod_log_debug("hostConnectBlockToBlock(%u, %u, %u)", row, blockA, blockB);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(blockA < NUM_BLOCKS_PER_PRESET);
    assert(blockB < NUM_BLOCKS_PER_PRESET);

    Block& blockdataA(_current.chains[row].blocks[blockA]);
    assert_return(blockdataA.plugin != nullptr,);

    Block& blockdataB(_current.chains[row].blocks[blockB]);
    assert_return(blockdataB.plugin != nullptr,);

    const HostBlockPair hbpA = _mapper.get(_current.preset, row, blockA);
    assert_return(hbpA.id != kMaxHostInstances,);

    const HostBlockPair hbpB = _mapper.get(_current.preset, row, blockB);
    assert_return(hbpB.id != kMaxHostInstances,);

    std::string origin, target;

    // collect audio ports from each block
    std::vector<std::string> portsA;
    std::vector<std::string> portsB;
    portsA.reserve(2);
    portsB.reserve(2);

    constexpr uint32_t testFlags = Lv2PortIsAudio|Lv2PortIsOutput|Lv2PortIsSidechain;
    for (const Lv2Port& port : blockdataA.plugin->ports)
    {
        if ((port.flags & testFlags) != (Lv2PortIsAudio|Lv2PortIsOutput))
            continue;

        portsA.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbpA.id, port.symbol.c_str()));

        if (hbpA.pair != kMaxHostInstances)
        {
            portsA.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbpA.pair, port.symbol.c_str()));
            break;
        }
    }

    for (const Lv2Port& port : blockdataB.plugin->ports)
    {
        if ((port.flags & testFlags) != Lv2PortIsAudio)
            continue;

        portsB.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbpB.id, port.symbol.c_str()));

        if (hbpB.pair != kMaxHostInstances)
        {
            portsB.push_back(format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbpB.pair, port.symbol.c_str()));
            break;
        }
    }

    assert(!portsA.empty());
    assert(!portsB.empty());

    _host.connect(portsA[0].c_str(), portsB[0].c_str());

    /**/ if (portsA.size() > portsB.size())
        _host.connect(portsA[1].c_str(), portsB[0].c_str());
    else if (portsA.size() < portsB.size())
        _host.connect(portsA[0].c_str(), portsB[1].c_str());
    else if (portsA.size() == 2)
        _host.connect(portsA[1].c_str(), portsB[1].c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectBlockToChainInput(const uint8_t row, const uint8_t block)
{
    hostConnectChainInputAction(row, block, true);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectBlockToChainOutput(const uint8_t row, const uint8_t block)
{
    hostConnectChainOutputAction(row, block, true);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectChainEndpoints(const uint8_t row)
{
    hostConnectChainEndpointsAction(row, true);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectAll(const bool disconnectSideChains)
{
    mod_log_debug("hostDisconnectAll(%s)", bool2str(disconnectSideChains));

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            if (isNullBlock(_current.chains[row].blocks[bl]))
                continue;

            hostDisconnectAllBlockInputs(row, bl, disconnectSideChains);
            hostDisconnectAllBlockOutputs(row, bl, disconnectSideChains);
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectAllBlockInputs(const uint8_t row,
                                                 const uint8_t block,
                                                 const bool disconnectSideChains)
{
    hostDisconnectBlockAction(_current.chains[row].blocks[block],
                              _mapper.get(_current.preset, row, block),
                              false,
                              disconnectSideChains);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectAllBlockOutputs(const uint8_t row,
                                                  const uint8_t block,
                                                  const bool disconnectSideChains)
{
    hostDisconnectBlockAction(_current.chains[row].blocks[block],
                              _mapper.get(_current.preset, row, block),
                              true,
                              disconnectSideChains);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectAllBlockInputs(const Block& blockdata,
                                                 const HostBlockPair& hbp,
                                                 const bool disconnectSideChains)
{
    hostDisconnectBlockAction(blockdata, hbp, true, disconnectSideChains);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectAllBlockOutputs(const Block& blockdata,
                                                  const HostBlockPair& hbp,
                                                  const bool disconnectSideChains)
{
    hostDisconnectBlockAction(blockdata, hbp, false, disconnectSideChains);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectChainEndpoints(const uint8_t row)
{
    hostConnectChainEndpointsAction(row, false);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostClearAndLoadCurrentBank()
{
    mod_log_debug("hostClearAndLoadCurrentBank()");

    if (_firstboot)
    {
        _firstboot = false;
        _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOffWithoutFadeOut);
    }
    else
    {
        _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOffWithFadeOut);

        std::vector<int16_t> instances;
        instances.reserve(kMaxHostInstances);

        for (uint8_t pr = 0; pr < NUM_PRESETS_PER_BANK; ++pr)
        {
            for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
            {
                for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                {
                    const HostBlockPair hbp = _mapper.get(pr, row, bl);

                    if (hbp.id == kMaxHostInstances)
                        continue;

                    instances.push_back(hbp.id);

                    if (hbp.pair != kMaxHostInstances)
                        instances.push_back(hbp.pair);
                }
            }
        }

        switch (instances.size())
        {
        case 0:
            break;
        case 1:
            _host.remove(instances.front());
            break;
        default:
            _host.multi_remove(instances.size(), instances.data());
            break;
        }
    }

    _host.remove(-1);
    _mapper.reset();
    _current.numLoadedPlugins = 0;
    _current.dirty = false;

    for (uint8_t row = 1; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        _current.chains[row].capture.fill({});
        _current.chains[row].playback.fill({});
        _current.chains[row].captureId.fill(kMaxHostInstances);
        _current.chains[row].playbackId.fill(kMaxHostInstances);
    }

    for (uint8_t pr = 0; pr < NUM_PRESETS_PER_BANK; ++pr)
        hostLoadPreset(pr);

    _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOnWithFadeIn);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectChainEndpointsAction(const uint8_t row, const bool connect)
{
    mod_log_debug("hostConnectChainInputAction(%u, %s)", row, bool2str(connect));
    assert(row < NUM_BLOCK_CHAIN_ROWS);

    const ChainRow& chain(_current.chains[row]);
    assert(!chain.capture[0].empty());
    assert(!chain.capture[1].empty());

    if (row == 0)
    {
        // playback side cannot be empty
        assert(!chain.playback[0].empty());
    }
    else
    {
        // playback side is allowed to be empty
        if (chain.playback[0].empty())
            return;
    }

    assert(!chain.playback[1].empty());

    bool (Host::*const call)(const char*, const char*, bool) = connect ? &Host::connect : &Host::disconnect;
    (_host.*call)(chain.capture[0].c_str(), chain.playback[0].c_str(), true);
    (_host.*call)(chain.capture[1].c_str(), chain.playback[1].c_str(), true);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectChainInputAction(const uint8_t row, const uint8_t block, const bool connect)
{
    mod_log_debug("hostConnectChainInputAction(%u, %u, %s)", row, block, bool2str(connect));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(!isNullBlock(_current.chains[row].blocks[block]));

    Block& blockdata(_current.chains[row].blocks[block]);
    assert_return(blockdata.plugin != nullptr,);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances,);

    bool (Host::*const call)(const char*, const char*, bool) = connect ? &Host::connect : &Host::disconnect;
    std::string origin, target;

    for (size_t i = 0, j = 0; i < blockdata.plugin->ports.size() && j < 2; ++i)
    {
        if ((blockdata.plugin->ports[i].flags & (Lv2PortIsAudio|Lv2PortIsOutput)) != Lv2PortIsAudio)
            continue;
        if ((blockdata.plugin->ports[i].flags & Lv2PortIsSidechain) != 0)
            continue;

        origin = _current.chains[row].capture[j++];
        target = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, blockdata.plugin->ports[i].symbol.c_str());
        assert_continue(!origin.empty());
        (_host.*call)(origin.c_str(), target.c_str(), false);

        if (hbp.pair != kMaxHostInstances)
        {
            origin = _current.chains[row].capture[j++];
            target = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, blockdata.plugin->ports[i].symbol.c_str());
            assert_continue(!origin.empty());
            (_host.*call)(origin.c_str(), target.c_str(), false);
            return;
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostConnectChainOutputAction(const uint8_t row, const uint8_t block, const bool connect)
{
    mod_log_debug("hostConnectChainOutputAction(%u, %u, %s)", row, block, bool2str(connect));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    const ChainRow& chain(_current.chains[row]);
    assert(!isNullBlock(chain.blocks[block]));

    // playback side is allowed to be empty
    if (chain.playback[0].empty())
        return;

    assert(!chain.playback[1].empty());

    const Block& blockdata(chain.blocks[block]);
    assert_return(blockdata.plugin != nullptr,);

    const HostBlockPair hbp = _mapper.get(_current.preset, row, block);
    assert_return(hbp.id != kMaxHostInstances,);

    bool (Host::*const call)(const char*, const char*, bool) = connect ? &Host::connect : &Host::disconnect;
    std::string origin, target;
    int dsti = 0;

    for (size_t i = 0; i < blockdata.plugin->ports.size() && dsti < 2; ++i)
    {
        if ((blockdata.plugin->ports[i].flags & (Lv2PortIsAudio|Lv2PortIsOutput)) != (Lv2PortIsAudio|Lv2PortIsOutput))
            continue;
        if ((blockdata.plugin->ports[i].flags & Lv2PortIsSidechain) != 0)
            continue;

        origin = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, blockdata.plugin->ports[i].symbol.c_str());
        target = chain.playback[dsti++];
        (_host.*call)(origin.c_str(), target.c_str(), false);

        if (hbp.pair != kMaxHostInstances)
        {
            origin = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, blockdata.plugin->ports[i].symbol.c_str());
            target = chain.playback[dsti++];
            (_host.*call)(origin.c_str(), target.c_str(), false);
            return;
        }
    }

    if (dsti == 1)
        (_host.*call)(origin.c_str(), chain.playback[1].c_str(), false);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectBlockAction(const Block& blockdata,
                                              const HostBlockPair& hbp,
                                              const bool outputs,
                                              const bool disconnectSideChains)
{
    mod_log_debug("hostDisconnectBlockAction(..., {%u, %u}, %s, %s)",
                  hbp.id, hbp.pair, bool2str(outputs), bool2str(disconnectSideChains));
    assert(!isNullBlock(blockdata));
    assert(hbp.id != kMaxHostInstances);

    assert_return(blockdata.plugin != nullptr,);

    const unsigned int ioflags = Lv2PortIsAudio | (outputs ? Lv2PortIsOutput : 0);
    unsigned int flagsToCheck = Lv2PortIsAudio | Lv2PortIsOutput;
    if (!disconnectSideChains)
        flagsToCheck |= Lv2PortIsSidechain;
    std::string origin;

    for (const Lv2Port& port : blockdata.plugin->ports)
    {
        if ((port.flags & flagsToCheck) != ioflags)
            continue;

        origin = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str());
        _host.disconnect_all(origin.c_str());

        if (hbp.pair != kMaxHostInstances)
        {
            origin = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str());
            _host.disconnect_all(origin.c_str());
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostEnsureStereoChain(const uint8_t preset,
                                          const uint8_t row,
                                          const uint8_t blockStart,
                                          const bool recursive)
{
    mod_log_debug("hostEnsureStereoChain(%u, %u, %u, %s)", preset, row, blockStart, bool2str(recursive));
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(blockStart < NUM_BLOCKS_PER_PRESET);

    const bool active = preset == _current.preset;
    ChainRow& chain = active ? _current.chains[row] : _presets[preset].chains[row];
    assert(!chain.capture[0].empty());
    assert(!chain.capture[1].empty());

    // bool changed = false;
    bool previousPluginStereoOut = shouldBlockBeStereo(chain, preset, row, blockStart);

    // ----------------------------------------------------------------------------------------------------------------
    // part 1: deal with dual-mono and disconnect blocks where needed

    bool sideChainToBeUpdated = false;

    for (uint8_t bl = blockStart; bl < NUM_BLOCKS_PER_PRESET; ++bl)
    {
        const Block& blockdata(chain.blocks[bl]);
        if (isNullBlock(blockdata))
            continue;

        const bool oldDualmono = _mapper.get(preset, row, bl).pair != kMaxHostInstances;
        // activate dual mono if previous plugin is stereo or also dualmono
        bool newDualmono = false;
        if (blockdata.meta.numInputs == 1) 
        {
            newDualmono = previousPluginStereoOut;
            if ((blockdata.meta.numSideInputs != 0) && 
                !newDualmono && 
                (row + 1 < NUM_BLOCK_CHAIN_ROWS))
            {
                // if dual mono wasn't enforced by current row, it might be enforced by next row
                ChainRow& chain2data(active ? _current.chains[row + 1] : _presets[preset].chains[row + 1]);
                newDualmono = shouldBlockBeStereo(chain2data, preset, row + 1, NUM_BLOCKS_PER_PRESET);
            }
        }

        previousPluginStereoOut = blockdata.meta.numOutputs == 2 || newDualmono;

        if (oldDualmono != newDualmono)
        {
            if (newDualmono)
            {
                const uint16_t pair = _mapper.add_pair(preset, row, bl);

                if (!hostLoadInstance(blockdata, pair, active))
                {
                    // adding pair failed
                    // -> stereo chain will be summed to mono from here on
                    _host.remove(_mapper.remove_pair(preset, row, bl));
                    newDualmono = false;
                    continue;
                }

                // reset original block instance so the pair of blocks are in sync
                const HostBlockPair hbp = _mapper.get(preset, row, bl);
                _host.pre_run(hbp.id, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, 0, nullptr);
            }
            else
            {
                _host.remove(_mapper.remove_pair(preset, row, bl));
            }
        }

        // disconnect also sidechain outputs in case of outdated connection
        // (will be reconnected hostEnsureStereoChain(..., row + 1, ...))
        if (active)
            hostDisconnectAllBlockOutputs(row, bl, true);

        // redo sideIO (if applicable) due to add/remove
        const HostBlockPair hbp = _mapper.get(preset, row, bl);
        hostSetupSideIO(preset, row, bl, hbp);

        // NOTE: sidechain update not needed if mono -> dual mono update of sidechain playback target block
        // was triggered from sidechain (recursive == true)
        if ((blockdata.meta.numSideOutputs != 0) ||
            (blockdata.meta.numSideInputs != 0 && !recursive))
        {
            assert_continue(row + 1 < NUM_BLOCK_CHAIN_ROWS);
            sideChainToBeUpdated = true;
        }
    }

    // after all required dual mono blocks have been created above, update "sidechain" mono/stereo setup
    if (sideChainToBeUpdated)
        hostEnsureStereoChain(preset, row + 1, 0, true);

    // ensure stereo / dual mono for possible other rows serving as playback targets
    if (row > 0 && chain.playbackId[0] != kMaxHostInstances)
    {
        HostInstanceMapper::BlockAndRow blockRow = _mapper.get_block_with_id(preset, chain.playbackId[0]);
        hostEnsureStereoChain(preset, blockRow.row, blockRow.block, true);
    }

    // ----------------------------------------------------------------------------------------------------------------
    // part 2: handle connections (if active preset)

    if (! active)
        return;

    std::array<bool, NUM_BLOCKS_PER_PRESET> loaded;
    uint8_t firstBlock = UINT8_MAX;
    uint8_t lastBlock = UINT8_MAX;
    uint8_t numLoadedPlugins = 0;
    for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
    {
        if ((loaded[bl] = !isNullBlock(chain.blocks[bl])))
        {
            ++numLoadedPlugins;

            if (firstBlock == UINT8_MAX)
                firstBlock = bl;

            lastBlock = bl;
        }
    }

    if (numLoadedPlugins == 0)
    {
        // direct connections
        hostConnectChainEndpoints(row);
        return;
    }

    assert(firstBlock != UINT8_MAX);
    assert(lastBlock != UINT8_MAX);

    // direct connections
    hostDisconnectChainEndpoints(row);

    // first and last blocks
    hostConnectBlockToChainInput(row, firstBlock);
    hostConnectBlockToChainOutput(row, lastBlock);

    // in between blocks
    for (uint8_t bl1 = firstBlock; bl1 <= lastBlock && bl1 < NUM_BLOCKS_PER_PRESET; ++bl1)
    {
        if (! loaded[bl1])
            continue;

        for (uint8_t bl2 = bl1 + 1; bl2 < NUM_BLOCKS_PER_PRESET; ++bl2)
        {
            if (! loaded[bl2])
                continue;

            hostConnectBlockToBlock(row, bl1, bl2);
            break;
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostSetupSideIO(const uint8_t preset,
                                    const uint8_t row,
                                    const uint8_t block,
                                    const HostBlockPair hbp)
{
    mod_log_debug("hostSetupSideIO(%u, %u, %u, {%u, %u})", preset, row, block, hbp.id, hbp.pair);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);
    assert(hbp.id != kMaxHostInstances);

    const bool active = _current.preset == preset;
    const Block& blockdata(active ? _current.chains[row].blocks[block] : _presets[preset].chains[row].blocks[block]);
    assert(!isNullBlock(blockdata));
    assert_return(blockdata.plugin != nullptr,);

    if (blockdata.meta.numSideInputs == 0 && blockdata.meta.numSideOutputs == 0)
        return;

    // next row must be available for use if adding side IO
    assert_return(row + 1 < NUM_BLOCK_CHAIN_ROWS,);

    ChainRow& nextChainRow = active ? _current.chains[row + 1] : _presets[preset].chains[row + 1];

    // side input requires something to connect from
    if (blockdata.meta.numSideInputs != 0)
    {
        // must have matching capture side
        assert_return(!nextChainRow.capture[0].empty(),);
        assert_return(!nextChainRow.capture[1].empty(),);

        constexpr uint32_t flagsToCheck = Lv2PortIsAudio|Lv2PortIsSidechain|Lv2PortIsOutput;
        constexpr uint32_t flagsWanted = Lv2PortIsAudio|Lv2PortIsSidechain;

        for (const Lv2Port& port : blockdata.plugin->ports)
        {
            if ((port.flags & flagsToCheck) != flagsWanted)
                continue;

            nextChainRow.playback[0] = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str());
            nextChainRow.playbackId[0] = hbp.id;

            if (hbp.pair != kMaxHostInstances)
            {
                nextChainRow.playback[1] = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str());
                nextChainRow.playbackId[1] = hbp.pair;
            }
            else
            {
                nextChainRow.playback[1] = nextChainRow.playback[0];
                nextChainRow.playbackId[1] = nextChainRow.playbackId[0];
            }
            break;
        }
    }

    if (blockdata.meta.numSideOutputs != 0)
    {
        constexpr uint32_t flags = Lv2PortIsAudio|Lv2PortIsSidechain|Lv2PortIsOutput;

        for (const Lv2Port& port : blockdata.plugin->ports)
        {
            if ((port.flags & flags) != flags)
                continue;

            nextChainRow.capture[0] = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.id, port.symbol.c_str());
            nextChainRow.captureId[0] = hbp.id;

            if (hbp.pair != kMaxHostInstances)
            {
                nextChainRow.capture[1] = format(MOD_HOST_EFFECT_PREFIX "%d:%s", hbp.pair, port.symbol.c_str());
                nextChainRow.captureId[1] = hbp.pair;
            }
            else
            {
                nextChainRow.capture[1] = nextChainRow.capture[0];
                nextChainRow.captureId[1] = nextChainRow.captureId[0];
            }

            break;
        }
    }
}
// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostRemoveAllBlockBindings(const uint8_t row, const uint8_t block)
{
    mod_log_debug("hostRemoveAllBlockBindings(%u, %u)", row, block);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    Block& blockdata(_current.chains[row].blocks[block]);
    assert(!isNullBlock(blockdata));

    blockdata.meta.enable.hwbinding = UINT8_MAX;

    for (Parameter& paramdata : blockdata.parameters)
    {
        if (isNullURI(paramdata.symbol))
            break;
        paramdata.meta.hwbinding = UINT8_MAX;
    }

    for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
    {
        _current.bindings[hwid].value = 0.0;

        std::list<ParameterBinding>& bindings(_current.bindings[hwid].parameters);

    restartParameter:
        for (ParameterBindingIteratorConst it = bindings.cbegin(), end = bindings.cend(); it != end; ++it)
        {
            if (it->row != row)
                continue;
            if (it->block != block)
                continue;

            bindings.erase(it);
            _current.dirty = true;
            goto restartParameter;
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostRemoveInstanceForBlock(const uint8_t row, const uint8_t block)
{
    mod_log_debug("hostRemoveInstanceForBlock(%u, %u)", row, block);
    assert(row < NUM_BLOCK_CHAIN_ROWS);
    assert(block < NUM_BLOCKS_PER_PRESET);

    if (const HostBlockPair hbp = _mapper.remove(_current.preset, row, block); hbp.id != kMaxHostInstances)
        hostRemoveBlockPair(hbp);

   #if NUM_BLOCK_CHAIN_ROWS != 1
    if (row == 0)
    {
        const Block& blockdata(_current.chains[row].blocks[block]);
        assert(!isNullBlock(blockdata));

        if (blockdata.meta.numSideInputs != 0)
        {
            _current.chains[row + 1].playback.fill({});
            _current.chains[row + 1].playbackId.fill(kMaxHostInstances);
        }

        if (blockdata.meta.numSideOutputs != 0)
        {
            _current.chains[row + 1].capture.fill({});
            _current.chains[row + 1].captureId.fill(kMaxHostInstances);
        }
    }
   #endif
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::jsonPresetLoad(Preset& presetdata, const nlohmann::json& jpreset, const bool discardMetadata) const
{
    // ----------------------------------------------------------------------------------------------------------------
    // always do cleanup before anything else, for optional values that might not get set

    for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
    {
        presetdata.scenes[s].state = HostConnector::kSceneUnused;
        presetdata.scenes[s].name.clear();
    }

    // ----------------------------------------------------------------------------------------------------------------
    // background

    {
        uint32_t color = 0;
        std::string style;

        if (jpreset.contains("background"))
        {
            const auto& jbackground = jpreset["background"];

            try {
                color = jbackground["color"].get<uint32_t>();
                style = jbackground["style"].get<std::string>();
            } catch (...) {
                mod_log_warn("jsonPresetLoad(): preset contains invalid background");
            }
        }

        presetdata.background.color = color;
        presetdata.background.style = style;
    }

    // ----------------------------------------------------------------------------------------------------------------
    // chains (NOTE needs to be before "bindings" step, as it accesses and modifies parameter data)

    if (jpreset.contains("chains"))
    {
        const auto& jchains = jpreset["chains"];
        std::string uri;

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            ChainRow& chaindata(presetdata.chains[row]);

            if (row != 0)
            {
                chaindata.capture.fill({});
                chaindata.playback.fill({});
            }

            chaindata.captureId.fill(kMaxHostInstances);
            chaindata.playbackId.fill(kMaxHostInstances);

            const std::string jrowid = std::to_string(row + 1);
            if (! jchains.contains(jrowid))
            {
                for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                    resetBlock(chaindata.blocks[bl]);
                continue;
            }

            const auto& jchain = jchains[jrowid];

            if (! jchain.contains("blocks"))
            {
                mod_log_warn("jsonPresetLoad(): preset chain row %d does not contain blocks", row + 1);
                for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                    resetBlock(chaindata.blocks[bl]);
                continue;
            }

            const auto& jblocks = jchain["blocks"];

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                Block& blockdata = presetdata.chains[row].blocks[bl];

                const std::string jblockid = std::to_string(bl + 1);
                if (! jblocks.contains(jblockid))
                {
                    resetBlock(blockdata);
                    continue;
                }

                const auto& jblock = jblocks[jblockid];

                if (jblock.contains("uri"))
                {
                    try {
                        uri = jblock["uri"].get<std::string>();
                    } catch (...) {
                        mod_log_warn("jsonPresetLoad(): block %u contains invalid uri", bl + 1);
                        uri.clear();
                    }
                }
                else
                {
                    mod_log_info("jsonPresetLoad(): block %u does not include uri", bl + 1);
                    uri.clear();
                }

                if (isNullURI(uri))
                {
                    resetBlock(blockdata);
                    continue;
                }

                const std::shared_ptr<const Lv2Plugin> plugin = !isNullURI(uri)
                                                              ? lv2world.getPluginByURI(uri.c_str())
                                                              : nullptr;

                if (plugin == nullptr)
                {
                    mod_log_info("jsonPresetLoad(): plugin with uri '%s' not available", uri.c_str());
                    resetBlock(blockdata);
                    continue;
                }

                uint8_t numInputs, numOutputs, numSideInputs, numSideOutputs;
                if (!getSupportedPluginIO(plugin, numInputs, numOutputs, numSideInputs, numSideOutputs))
                {
                    mod_log_info("jsonPresetLoad(): plugin with uri '%s' has invalid IO, using empty block", uri.c_str());
                    resetBlock(blockdata);
                    continue;
                }

                initBlock(blockdata, plugin, numInputs, numOutputs, numSideInputs, numSideOutputs);

                // ----------------------------------------------------------------------------------------------------
                // enabled

                {
                    bool enabled = true;

                    if (jblock.contains("enabled"))
                    {
                        try {
                            enabled = jblock["enabled"].get<bool>();
                        } catch (...) {
                            mod_log_warn("jsonPresetLoad(): block %u contains invalid enabled state", bl + 1);
                        }
                    }

                    blockdata.enabled = enabled;
                    blockdata.scenes.enableValues.fill(enabled);
                }

                // ----------------------------------------------------------------------------------------------------
                // quickpot

                if (jblock.contains("quickpot"))
                {
                    std::string quickpot;

                    try {
                        quickpot = jblock["quickpot"].get<std::string>();
                    } catch (...) {
                        mod_log_warn("jsonPresetLoad(): block %u contains invalid quickpot", bl + 1);
                    }

                    if (!quickpot.empty())
                    {
                        if (const auto it = blockdata.parameterSymbolToIndexMap.find(quickpot);
                            it != blockdata.parameterSymbolToIndexMap.end())
                        {
                            blockdata.quickpotSymbol = quickpot;
                            blockdata.meta.quickpotIndex = it->second;
                        }
                    }
                }

                // ----------------------------------------------------------------------------------------------------
                // parameters

                if (jblock.contains("parameters"))
                {
                    const auto& jparams = jblock["parameters"];
                    for (uint8_t p = 0; p < MAX_PARAMS_PER_BLOCK; ++p)
                    {
                        const std::string jparamid = std::to_string(p + 1);

                        if (! jparams.contains(jparamid))
                            break;

                        const auto& jparam = jparams[jparamid];
                        if (! (jparam.contains("symbol") && jparam.contains("value")))
                        {
                            mod_log_info("jsonPresetLoad(): parameter %u is missing symbol and/or value", p);
                            continue;
                        }

                        const std::string symbol = jparam["symbol"].get<std::string>();

                        if (blockdata.parameterSymbolToIndexMap.find(symbol) == blockdata.parameterSymbolToIndexMap.end())
                        {
                            mod_log_info("jsonPresetLoad(): parameter with '%s' symbol does not exist in plugin", symbol.c_str());
                            continue;
                        }

                        const uint8_t paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
                        Parameter& paramdata = blockdata.parameters[paramIndex];

                        if (isNullURI(paramdata.symbol))
                            continue;
                        if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                            continue;

                        paramdata.value = std::clamp<float>(jparam["value"].get<double>(),
                                                            paramdata.meta.min,
                                                            paramdata.meta.max);

                        paramdata.scenes.values.fill(paramdata.value);
                    }
                }

                // ----------------------------------------------------------------------------------------------------
                // properties

                if (jblock.contains("properties"))
                {
                    const auto& jprops = jblock["properties"];
                    for (uint8_t p = 0; p < MAX_PARAMS_PER_BLOCK; ++p)
                    {
                        const std::string jpropid = std::to_string(p + 1);

                        if (! jprops.contains(jpropid))
                            break;

                        const auto& jprop = jprops[jpropid];
                        if (! (jprop.contains("uri") && jprop.contains("value")))
                        {
                            mod_log_info("jsonPresetLoad(): property %u is missing uri and/or value", p);
                            continue;
                        }

                        const std::string propuri = jprop["uri"].get<std::string>();

                        if (blockdata.propertyURIToIndexMap.find(propuri) == blockdata.propertyURIToIndexMap.end())
                        {
                            mod_log_info("jsonPresetLoad(): property with '%s' uri does not exist in plugin", uri.c_str());
                            continue;
                        }

                        const uint8_t propIndex = blockdata.propertyURIToIndexMap[propuri];
                        Property& propdata = blockdata.properties[propIndex];

                        if (isNullURI(propdata.uri))
                            continue;
                        if ((propdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
                            continue;

                        propdata.value = jprop["value"].get<std::string>();
                    }
                }

                // ----------------------------------------------------------------------------------------------------
                // scenes

                if (jblock.contains("scenes"))
                {
                    const auto& jscenes = jblock["scenes"];

                    for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
                    {
                        const std::string jsceneid = std::to_string(s + 1);

                        if (! jscenes.contains(jsceneid))
                            continue;

                        const auto& jscene = jscenes[jsceneid];

                        if (jscene.contains("enabled"))
                        {
                            bool enabled, valid;

                            try {
                                enabled = jscene["enabled"].get<bool>();
                                valid = true;
                            } catch (...) {
                                mod_log_warn("jsonPresetLoad(): block %u contains invalid enabled scene", bl + 1);
                                valid = false;
                            }

                            if (valid)
                            {
                                if (! blockdata.meta.enable.hasScenes)
                                {
                                    blockdata.meta.enable.hasScenes = true;
                                    ++blockdata.meta.numParametersInScenes;
                                }

                                blockdata.scenes.enableValues[s] = enabled;
                                presetdata.scenes[s].state = HostConnector::kSceneInUse;
                            }
                        }

                        if (jscene.contains("parameters"))
                        {
                            const auto& jsceneparams = jscene["parameters"];

                            if (jsceneparams.is_array())
                            {
                                std::string symbol;
                                double value;

                                for (const auto& jsceneparam : jsceneparams)
                                {
                                    bool missing = false;
                                    if (! jsceneparam.contains("symbol"))
                                    {
                                        mod_log_info("jsonPresetLoad(): scene parameter is missing symbol");
                                        missing = true;
                                    }
                                    if (! jsceneparam.contains("value"))
                                    {
                                        mod_log_info("jsonPresetLoad(): scene parameter is missing value");
                                        missing = true;
                                    }
                                    if (missing)
                                        continue;

                                    try {
                                        symbol = jsceneparam["symbol"].get<std::string>();
                                    } catch (...) {
                                        mod_log_warn("jsonPresetLoad(): scene parameter contains invalid symbol");
                                        continue;
                                    }
                                    try {
                                        value = jsceneparam["value"].get<double>();
                                    } catch (...) {
                                        mod_log_warn("jsonPresetLoad(): scene parameter contains invalid value");
                                        continue;
                                    }

                                    if (blockdata.parameterSymbolToIndexMap.find(symbol) == blockdata.parameterSymbolToIndexMap.end())
                                    {
                                        mod_log_info("jsonPresetLoad(): scene parameter with '%s' symbol does not exist", symbol.c_str());
                                        continue;
                                    }

                                    const uint8_t paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
                                    Parameter& paramdata = blockdata.parameters[paramIndex];

                                    if (isNullURI(paramdata.symbol))
                                        continue;
                                    if (! shouldSaveParameterToPreset(paramdata.meta.flags))
                                        continue;

                                    if ((paramdata.meta.flags & Lv2ParameterInScene) == 0)
                                    {
                                        paramdata.meta.flags |= Lv2ParameterInScene;
                                        ++blockdata.meta.numParametersInScenes;
                                    }

                                    paramdata.scenes.values[s] = std::clamp<float>(value,
                                                                                   paramdata.meta.min,
                                                                                   paramdata.meta.max);
                                    presetdata.scenes[s].state = HostConnector::kSceneInUse;
                                }
                            }
                        }
                    }
                }

                blockdata.scenes.lastSavedEnableValues = blockdata.scenes.enableValues;

                for (Parameter& paramdata : blockdata.parameters)
                {
                    if (isNullURI(paramdata.symbol))
                        break;
                    paramdata.scenes.lastSavedValues = paramdata.scenes.values;
                }
            }
        }
    }
    else
    {
        mod_log_warn("jsonPresetLoad(): preset does not include any chains");

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            ChainRow& chaindata(presetdata.chains[row]);

            if (row != 0)
            {
                chaindata.capture.fill({});
                chaindata.playback.fill({});
            }

            chaindata.captureId.fill(kMaxHostInstances);
            chaindata.playbackId.fill(kMaxHostInstances);

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                resetBlock(chaindata.blocks[bl]);
        }
    }

    // ----------------------------------------------------------------------------------------------------------------
    // bindings (NOTE needs to be after "chains" step, as it accesses and modifies parameter data)

    if (jpreset.contains("bindings"))
    {
        const auto& jallbindings = jpreset["bindings"];

        for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
        {
            Bindings& bindings(presetdata.bindings[hwid]);

           #ifdef BINDING_ACTUATOR_IDS
            const std::string jbindingsid = kBindingActuatorIDs[hwid];
           #else
            const std::string jbindingsid = std::to_string(hwid + 1);
           #endif
            if (! jallbindings.contains(jbindingsid))
            {
                bindings.name.clear();
                bindings.parameters.clear();
                bindings.value = 0.0;
                continue;
            }

            const auto& jbindings = jallbindings[jbindingsid];

            // --------------------------------------------------------------------------------------------------------
            // name

            if (jbindings.contains("name"))
            {
                std::string name;

                try {
                    name = jbindings["name"].get<std::string>();
                } catch (...) {
                    mod_log_warn("jsonPresetLoad(): binding contains invalid name");
                }

                bindings.name = name;
            }
            else
            {
                bindings.name.clear();
            }

            // --------------------------------------------------------------------------------------------------------
            // parameters

            if (jbindings.contains("parameters"))
            {
                const auto& jbindingparams = jbindings["parameters"];
                if (jbindingparams.is_array())
                {
                    std::list<ParameterBinding> parameters;
                    std::string symbol;
                    int block, row;
                    float min = 0.f;
                    float max = 1.f;

                    for (const auto& jbindingparam : jbindingparams)
                    {
                        bool missing = false;
                        if (! jbindingparam.contains("row"))
                        {
                            mod_log_info("jsonPresetLoad(): binding is missing row");
                            missing = true;
                        }
                        if (! jbindingparam.contains("block"))
                        {
                            mod_log_info("jsonPresetLoad(): binding is missing block");
                            missing = true;
                        }
                        if (! jbindingparam.contains("symbol"))
                        {
                            mod_log_info("jsonPresetLoad(): binding is missing symbol");
                            missing = true;
                        }
                        if (missing)
                            continue;

                        try {
                            row = jbindingparam["row"].get<int>();
                        } catch (...) {
                            mod_log_warn("jsonPresetLoad(): binding contains invalid row");
                            continue;
                        }
                        try {
                            block = jbindingparam["block"].get<int>();
                        } catch (...) {
                            mod_log_warn("jsonPresetLoad(): binding contains invalid block");
                            continue;
                        }
                        try {
                            symbol = jbindingparam["symbol"].get<std::string>();
                        } catch (...) {
                            mod_log_warn("jsonPresetLoad(): binding contains invalid symbol");
                            continue;
                        }

                        if (row < 1 || row > NUM_BLOCK_CHAIN_ROWS)
                        {
                            mod_log_info("jsonPresetLoad(): binding has out of bounds row %d", row);
                            continue;
                        }
                        if (block < 1 || block > NUM_BLOCKS_PER_PRESET)
                        {
                            mod_log_info("jsonPresetLoad(): binding has out of bounds block %d", block);
                            continue;
                        }

                        bool hasRanges = false;
                        if (jbindingparam.contains("min") && jbindingparam.contains("max"))
                        {
                            do {
                                try {
                                    min = jbindingparam["min"].get<double>();
                                } catch (...) {
                                    mod_log_warn("jsonPresetLoad(): binding contains invalid min");
                                    break;
                                }
                                try {
                                    max = jbindingparam["max"].get<double>();
                                } catch (...) {
                                    mod_log_warn("jsonPresetLoad(): binding contains invalid max");
                                    break;
                                }
                                hasRanges = true;
                            } while (false);
                        }

                        Block& blockdata = presetdata.chains[row - 1].blocks[block - 1];

                        if (symbol == ":bypass")
                        {
                            blockdata.meta.enable.hwbinding = hwid;

                           #ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
                            if (kBindingActuatorParamChangesNotSaved[hwid])
                            {
                                setEnableChangesNotSavedToPreset(blockdata, true);
                            }
                           #endif

                            parameters.push_back({
                                .row = static_cast<uint8_t>(row - 1),
                                .block = static_cast<uint8_t>(block - 1),
                                .min = min,
                                .max = max,
                                .parameterSymbol = ":bypass",
                                .meta = {
                                    .block = blockdata,
                                    .parameterIndex = 0,
                                    .isBypass = true,
                                },
                            });
                            continue;
                        }

                        bool found = false;
                        for (uint8_t p = 0, size = blockdata.parameters.size(); p < size; ++p)
                        {
                            Parameter& paramdata = blockdata.parameters[p];

                            if (isNullURI(paramdata.symbol))
                                break;
                            // NOTE we always save all bindings
                            // the check here needs to be custom to allow virtual params
                            if ((paramdata.meta.flags & Lv2PortIsOutput) != 0)
                                continue;
                            if ((paramdata.meta.flags & (Lv2ParameterHidden|Lv2ParameterSavedToPreset)) == Lv2ParameterHidden)
                                continue;
                            if (paramdata.symbol != symbol)
                                continue;

                            if (! hasRanges)
                            {
                                min = paramdata.meta.min;
                                max = paramdata.meta.max;
                            }

                            paramdata.meta.hwbinding = hwid;
                           #ifdef BINDING_ACTUATOR_PARAM_CHANGES_NOT_SAVED
                            if (kBindingActuatorParamChangesNotSaved[hwid])
                            {
                                setParamChangesNotSavedToPreset(blockdata, p, true);
                            }
                           #endif

                            parameters.push_back({
                                .row = static_cast<uint8_t>(row - 1),
                                .block = static_cast<uint8_t>(block - 1),
                                .min = min,
                                .max = max,
                                .parameterSymbol = symbol,
                                .meta = {
                                    .block = blockdata,
                                    .parameterIndex = p,
                                   #ifndef _DARKGLASS_DEVICE_PABLITO
                                    .isBypassParameter = false,
                                   #endif
                                    .parameter = paramdata,
                                },
                            });
                            found = true;
                            break;
                        }

                        if (! found)
                            mod_log_warn("jsonPresetLoad(): binding parameter %s not found in plugin", symbol.c_str());
                    }

                    std::swap(bindings.parameters, parameters);
                }
                else
                {
                    mod_log_info("jsonPresetLoad(): preset binding parameters is not an array");
                    bindings.parameters.clear();
                }
            }
            else
            {
                mod_log_info("jsonPresetLoad(): bindings is missing parameters");
                bindings.parameters.clear();
            }

            // --------------------------------------------------------------------------------------------------------
            // value

            if (jbindings.contains("value"))
            {
                double jvalue;

                try {
                    jvalue = jbindings["value"].get<double>();
                } catch (...) {
                    mod_log_warn("jsonPresetLoad(): binding contains invalid value");
                    continue;
                }

                bindings.value = std::clamp(jvalue, 0.0, 1.0);
            }
            else
            {
                mod_log_info("jsonPresetLoad(): bindings is missing value");
                bindings.value = 0.0;
            }
        }
    }
    else
    {
        mod_log_warn("jsonPresetLoad(): preset does not include any bindings");

        for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
        {
            presetdata.bindings[hwid].name.clear();
            presetdata.bindings[hwid].parameters.clear();
            presetdata.bindings[hwid].value = 0.0;
        }
    }

    // ----------------------------------------------------------------------------------------------------------------
    // name

    {
        std::string name;

        if (jpreset.contains("name"))
        {
            try {
                name = jpreset["name"].get<std::string>();
            } catch (...) {
                mod_log_warn("jsonPresetLoad(): preset contains invalid name");
            }
        }

        presetdata.name = name;
    }

    // ----------------------------------------------------------------------------------------------------------------
    // scene

    if (jpreset.contains("scene"))
    {
        try {
            presetdata.scene = jpreset["scene"].get<int>();
        } catch (...) {
            mod_log_warn("jsonPresetLoad(): preset contains invalid scene");
        }

        if (presetdata.scene >= NUM_SCENES_PER_PRESET)
            presetdata.scene = 0;
    }
    else
    {
        presetdata.scene = 0;
    }

    // ----------------------------------------------------------------------------------------------------------------
    // sceneNames

    if (jpreset.contains("sceneNames"))
    {
        const auto& jsceneNames = jpreset["sceneNames"];
        std::string jsceneid;
        std::string name;

        for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
        {
            jsceneid = std::to_string(s + 1);

            if (jsceneNames.contains(jsceneid))
            {
                try {
                    name = jsceneNames[jsceneid].get<std::string>();
                } catch (...) {
                    mod_log_warn("jsonPresetLoad(): preset contains invalid scene name");
                    name.clear();
                }

                presetdata.scenes[s].name = name;
                presetdata.scenes[s].state = HostConnector::kSceneInUse;
            }
            else
            {
                presetdata.scenes[s].name.clear();
            }
        }
    }
    else
    {
        for (Scene& scenedata : presetdata.scenes)
            scenedata.name.clear();

        // scene names not included, typically means no scenes present
        // make sure to activate the first scene as to match new-preset behaviour
        presetdata.scenes[0].state = HostConnector::kSceneInUse;
    }

    // ----------------------------------------------------------------------------------------------------------------
    // uuid

    {
        std::string uuid;

        if (jpreset.contains("uuid"))
        {
            try {
                uuid = jpreset["uuid"].get<std::string>();
            } catch (...) {
                mod_log_warn("jsonPresetLoad(): preset contains invalid uuid");
            }
        }

        if (!uuid.empty())
            presetdata.uuid = str2uuid(uuid);
        else
            presetdata.uuid = generateUUID();
    }

    // ----------------------------------------------------------------------------------------------------------------
    // metadata

    presetdata.metadata.clear();

    if (! discardMetadata && jpreset.contains("metadata"))
    {
        const auto& jmetadata = jpreset["metadata"];

        if (jmetadata.is_object())
        {
            for (auto it = jmetadata.cbegin(), end = jmetadata.cend(); it != end; ++it)
                presetdata.metadata[it.key()] = it.value();
        }
        else
        {
            mod_log_warn("jsonPresetLoad(): preset metadata is not an object");
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::jsonPresetSave(const Preset& presetdata, nlohmann::json& jpreset)
{
    jpreset = nlohmann::json::object({
        { "bindings", nlohmann::json::object({}) },
        { "chains", nlohmann::json::object({}) },
        { "name", presetdata.name },
        { "scene", presetdata.scene },
        { "uuid", uuid2str(presetdata.uuid) },
    });

    // ----------------------------------------------------------------------------------------------------------------
    // background

    if (! presetdata.background.style.empty())
    {
        auto& jbackground = jpreset["background"] = nlohmann::json::object({});
        jbackground["color"] = presetdata.background.color;
        jbackground["style"] = presetdata.background.style;
    }

    // ----------------------------------------------------------------------------------------------------------------
    // bindings

    {
        auto& jallbindings = jpreset["bindings"];

        for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
        {
            const Bindings& bindings(presetdata.bindings[hwid]);

            if (presetdata.bindings[hwid].parameters.size() == 0)
                continue;

           #ifdef BINDING_ACTUATOR_IDS
            const std::string jbindingsid = kBindingActuatorIDs[hwid];
           #else
            const std::string jbindingsid = std::to_string(hwid + 1);
           #endif
            auto& jbindings = jallbindings[jbindingsid] = nlohmann::json::object({
                { "parameters", nlohmann::json::array() },
                { "value", bindings.value },
            });

            if (! bindings.name.empty())
                jbindings["name"] = bindings.name;

            {
                auto& jbindingparams = jbindings["parameters"];

                for (const ParameterBinding& bindingdata : presetdata.bindings[hwid].parameters)
                {
                    jbindingparams.push_back(nlohmann::json::object({
                        { "row", bindingdata.row + 1 },
                        { "block", bindingdata.block + 1 },
                        { "min", bindingdata.min },
                        { "max", bindingdata.max },
                        { "symbol", bindingdata.parameterSymbol },
                    }));
                }
            }
        }
    }

    // ----------------------------------------------------------------------------------------------------------------
    // chains

    {
        auto& jchains = jpreset["chains"];

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            const ChainRow& chaindata(presetdata.chains[row]);

            if (chaindata.capture[0].empty())
                continue;

            const std::string jrowid = std::to_string(row + 1);
            auto& jchain = jchains[jrowid] = nlohmann::json::object({
                { "blocks", nlohmann::json::object({}) },
            });

            auto& jblocks = jchain["blocks"];

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                const Block& blockdata = chaindata.blocks[bl];

                if (isNullBlock(blockdata))
                    continue;

                // save operation must have converted these already
                assert(blockdata.meta.enable.tempSceneState == kTemporarySceneNone);

                const std::string jblockid = std::to_string(bl + 1);
                auto& jblock = jblocks[jblockid] = nlohmann::json::object({
                    { "parameters", nlohmann::json::object({}) },
                    { "properties", nlohmann::json::object({}) },
                    { "quickpot", blockdata.quickpotSymbol },
                    { "scenes", nlohmann::json::object({}) },
                    { "uri", blockdata.uri },
                });
                if (! blockdata.meta.enable.changesNotSavedToPreset)
                    jblock["enabled"] = blockdata.enabled;

                {
                    auto& jparams = jblock["parameters"];

                    for (uint8_t p = 0, jp = 0, size = blockdata.parameters.size(); p < size; ++p)
                    {
                        const Parameter& paramdata = blockdata.parameters[p];

                        if (isNullURI(paramdata.symbol))
                            break;
                        if (! shouldSaveParameterToPreset(paramdata.meta.flags))
                            continue;

                        // save operation must have converted these already
                        assert(paramdata.meta.tempSceneState == kTemporarySceneNone);

                        const std::string jparamid = std::to_string(++jp);
                        jparams[jparamid] = nlohmann::json::object({
                            { "symbol", paramdata.symbol },
                            { "name", paramdata.meta.name },
                            { "value", paramdata.value },
                        });
                    }
                }

                {
                    auto& jprops = jblock["properties"];

                    for (uint8_t p = 0, jp = 0, size = blockdata.properties.size(); p < size; ++p)
                    {
                        const Property& propdata = blockdata.properties[p];

                        if (isNullURI(propdata.uri))
                            break;
                        if (! shouldSavePropertyToPreset(propdata.meta.flags))
                            continue;

                        const std::string jpropid = std::to_string(++jp);
                        jprops[jpropid] = nlohmann::json::object({
                            { "uri", propdata.uri },
                            { "name", propdata.meta.name },
                            { "value", propdata.value },
                        });
                    }
                }

                if (hasScenes(blockdata))
                {
                    auto& jscenes = jblock["scenes"];

                    for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
                    {
                        // save operation must have converted these already
                        assert(presetdata.scenes[s].state != kSceneInUseTemporarily);

                        if (presetdata.scenes[s].state == kSceneUnused)
                            continue;

                        const std::string jsceneid = std::to_string(s + 1);
                        auto& jscene = jscenes[jsceneid] = nlohmann::json::object({
                            { "parameters", nlohmann::json::array() },
                        });

                        if (blockdata.meta.enable.hasScenes)
                            jscene["enabled"] = blockdata.scenes.enableValues[s];

                        {
                            auto& jsceneparams = jscene["parameters"];

                            for (const Parameter& paramdata : blockdata.parameters)
                            {
                                if (isNullURI(paramdata.symbol))
                                    break;
                                if (! shouldSaveParameterToPreset(paramdata.meta.flags))
                                    continue;
                                if ((paramdata.meta.flags & Lv2ParameterInScene) == 0)
                                    continue;

                                jsceneparams.push_back(nlohmann::json::object({
                                    { "symbol", paramdata.symbol },
                                    { "value", paramdata.scenes.values[s] },
                                }));
                            }
                        }
                    }
                }
            }
        }
    }

    // ----------------------------------------------------------------------------------------------------------------
    // sceneNames

    if (std::any_of(presetdata.scenes.cbegin(),
                    presetdata.scenes.cend(),
                    [](const Scene& scenedata){ return scenedata.state != kSceneUnused; }))
    {
        auto& jsceneNames = jpreset["sceneNames"] = nlohmann::json::object({});

        std::string jsceneid;
        for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
        {
            if (presetdata.scenes[s].state != kSceneUnused)
            {
                jsceneid = std::to_string(s + 1);
                jsceneNames[jsceneid] = presetdata.scenes[s].name;
            }
        }
    }

    // ----------------------------------------------------------------------------------------------------------------
    // metadata

    if (! presetdata.metadata.empty())
    {
        auto& jmetadata = jpreset["metadata"] = nlohmann::json::object({});

        for (const auto& item : presetdata.metadata)
            jmetadata[item.first] = item.second;
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostLoadPreset(const uint8_t preset)
{
    mod_log_debug("hostLoadPreset(%u)", preset);

    if (_current.preset == preset) {
        assert(_current.numLoadedPlugins == 0);
    }

    const bool active = _current.preset == preset;

    // for active preset, before making connections below,
    // disconnect possible endpoint direct connection left from previous empty preset
    if (active && _current.numLoadedPlugins == 0) 
    {
        hostDisconnectChainEndpoints(0);
    }

    // first pass for gathering all blocks to load
    std::vector<int16_t> instances;
    std::vector<const char*> uris;
    instances.reserve(kMaxHostInstances);
    uris.reserve(kMaxHostInstances);

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        const ChainRow& chaindata(active ? _current.chains[row] : _presets[preset].chains[row]);

        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            const Block& blockdata(chaindata.blocks[bl]);
            if (isNullBlock(blockdata))
                continue;

            instances.push_back(_mapper.add(preset, row, bl));
            uris.push_back(blockdata.uri.c_str());
        }
    }

    // load blocks in parallel
    switch (instances.size())
    {
    case 0:
        break;
    case 1:
        _host.preload(uris.front(), instances.front());
        break;
    default:
        _host.multi_preload(instances.size(), instances.data(), uris.data());
        break;
    }

    // setup for the loaded blocks
    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        const ChainRow& chaindata(active ? _current.chains[row] : _presets[preset].chains[row]);

        // related to active preset only
        uint8_t numLoadedPlugins = 0;

        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            const Block& blockdata(chaindata.blocks[bl]);
            if (isNullBlock(blockdata))
                continue;

            if (active)
                ++numLoadedPlugins;

            const HostBlockPair hbp = _mapper.get(preset, row, bl);

            hostSetupInstance(blockdata, hbp.id);
            if (active)
                _host.activate(hbp.id, true);

            hostSetupSideIO(preset, row, bl, hbp);
        }

        if (active)
            _current.numLoadedPlugins += numLoadedPlugins;
    }

    // add necessary dual mono pairs and make connections if active preset
    hostEnsureStereoChain(preset, 0);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostSwitchPreset(const Preset& prev, const uint8_t prevPreset, const uint8_t prevNumLoadedPlugins)
{
    mod_log_debug("hostSwitchPreset(...)");

    if (_current.preset == prevPreset) {
        assert(_current.numLoadedPlugins == 0);
    }

    bool oldloaded[NUM_BLOCK_CHAIN_ROWS][NUM_BLOCKS_PER_PRESET];

    // preallocating some data
    std::vector<int16_t> instances;
    std::vector<flushed_param> params;
    instances.reserve(kMaxHostInstances);
    params.reserve(MAX_PARAMS_PER_BLOCK);

    _current.dirty = false;
    _current.numLoadedPlugins = 0;

    // scope for fade-out, prev deactivate, new activate, fade-in
    {
        const Host::NonBlockingScopeWithAudioFades hnbs(_host);

        // step 1: disconnect and deactivate all plugins in prev preset
        // NOTE not removing plugins, done after processing is reenabled
        if (prevNumLoadedPlugins == 0)
        {
            std::memset(oldloaded, 0, sizeof(oldloaded));
            hostDisconnectChainEndpoints(0);
        }
        else
        {
            for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
            {
                uint8_t numLoadedPlugins = 0;

                for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
                {
                    const Block& blockdata(prev.chains[row].blocks[bl]);

                    if (! (oldloaded[row][bl] = !isNullBlock(blockdata)))
                        continue;

                    const HostBlockPair hbp = _mapper.get(prevPreset, row, bl);
                    hostDisconnectAllBlockInputs(blockdata, hbp);
                    hostDisconnectAllBlockOutputs(blockdata, hbp);

                    assert(hbp.id != kMaxHostInstances);

                    if (hbp.id != kMaxHostInstances)
                        instances.push_back(hbp.id);

                    if (hbp.pair != kMaxHostInstances)
                        instances.push_back(hbp.pair);

                    ++numLoadedPlugins;
                }

                if (numLoadedPlugins == 0 && !prev.chains[row].capture[0].empty())
                    hostDisconnectChainEndpoints(row);
            }
        }

        switch (instances.size())
        {
        case 0:
            break;
        case 1:
            _host.activate(instances.front(), false);
            break;
        default:
            _host.multi_activate(false, instances.size(), instances.data());
            break;
        }

        instances.clear();

        // step 2: activate all new plugins
        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(_current.chains[row].blocks[bl]))
                    continue;

                const HostBlockPair hbp = _mapper.get(_current.preset, row, bl);

                assert(hbp.id != kMaxHostInstances);

                if (hbp.id != kMaxHostInstances)
                    instances.push_back(hbp.id);

                if (hbp.pair != kMaxHostInstances)
                    instances.push_back(hbp.pair);
            }
        }

        switch (instances.size())
        {
        case 0:
            break;
        case 1:
            _host.activate(instances.front(), true);
            break;
        default:
            _host.multi_activate(true, instances.size(), instances.data());
            break;
        }

        // step 3: connect all new plugins
        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            uint8_t last = 0;
            uint8_t numLoadedPlugins = 0;

            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(_current.chains[row].blocks[bl]))
                    continue;

                const HostBlockPair hbp = _mapper.get(_current.preset, row, bl);

                assert(hbp.id != kMaxHostInstances);

                if (numLoadedPlugins == 0)
                    hostConnectBlockToChainInput(row, bl);
                else
                    hostConnectBlockToBlock(row, last, bl);

                hostSetupSideIO(_current.preset, row, bl, hbp);

                last = bl;
                ++numLoadedPlugins;
            }

            if (numLoadedPlugins != 0)
                hostConnectBlockToChainOutput(row, last);
            else if (!_current.chains[row].capture[0].empty())
                hostConnectChainEndpoints(row);

            _current.numLoadedPlugins += numLoadedPlugins;
        }
    }

    // audio is now processing new preset

    // scope for preloading default preset state and copying current port state cache
    {
        const Preset& defaults = _presets[prevPreset];
        Preset& inactivatedPreset = _presets[prevPreset];
        // bool defloaded[NUM_BLOCKS_PER_PRESET];

        const Host::NonBlockingScope hnbs(_host);

        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                const Block& defblockdata = defaults.chains[row].blocks[bl];
                const Block& prevblockdata = prev.chains[row].blocks[bl];
                Block& inactblockdata = inactivatedPreset.chains[row].blocks[bl];

                // using same plugin (or both empty)
                // already loaded plugin instance(s) will be kept
                if (defblockdata.uri == prevblockdata.uri)
                {
                    if (isNullBlock(defblockdata))
                        continue;

                    assert(defblockdata.parameters.size() == prevblockdata.parameters.size());
                    assert(defblockdata.parameters.size() == inactblockdata.parameters.size());
                    assert(defblockdata.properties.size() == prevblockdata.properties.size());
                    assert(defblockdata.properties.size() == inactblockdata.properties.size());

                    const HostBlockPair hbp = _mapper.get(prevPreset, row, bl);
                    assert_continue(hbp.id != kMaxHostInstances);

                    if (defblockdata.meta.enable.changesNotSavedToPreset)
                    {
                        // enabled value in _presets[] may have changed but not part of preset
                        // default enabled state is always true
                        inactblockdata.enabled = true;
                    }

                    if (defblockdata.enabled != prevblockdata.enabled)
                    {
                        hostBypassBlockPair(hbp, !defblockdata.enabled);
                    }

                    params.clear();

                    for (uint8_t p = 0, size = defblockdata.parameters.size(); p < size; ++p)
                    {
                        const Parameter& defparamdata(defblockdata.parameters[p]);
                        const Parameter& oldparamdata(prevblockdata.parameters[p]);
                        Parameter& inactparamdata(inactblockdata.parameters[p]);

                        if (isNullURI(defparamdata.symbol))
                            break;

                        // copy param state to _presets because it's not part of saved preset data
                        // but should be kept for next activation
                        inactparamdata.meta.state = oldparamdata.meta.state;

                        if ((defparamdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                            continue;
                        if (inactparamdata.meta.state == Lv2ParameterStateBlocked)
                            continue;

                        if ((defparamdata.meta.flags & Lv2ParameterChangesNotSavedToPreset) != 0)
                        {
                            // parameter value in _presets[] may have changed but not part of preset
                            inactparamdata.value = defparamdata.meta.def;
                        }

                        if (isEqual(defparamdata.value, oldparamdata.value))
                            continue;

                        params.push_back({ defparamdata.symbol.c_str(), defparamdata.value });
                    }

                    for (uint8_t p = 0, size = defblockdata.properties.size(); p < size; ++p)
                    {
                        const Property& defpropdata(defblockdata.properties[p]);
                        const Property& prevpropdata(prevblockdata.properties[p]);

                        if (isNullURI(defpropdata.uri))
                            break;
                        if ((defpropdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
                            continue;
                        if (defpropdata.value == prevpropdata.value)
                            continue;

                        hostPatchSetBlockPair(hbp, defpropdata);
                    }

                    // Already "pre-running" now so the preset is all ready for switching back to
                    hostPrerunBlockPair(hbp, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, params);
                    
                    continue;
                }

                // different plugin, unload old one if there is any
                if (oldloaded[row][bl])
                {
                    if (const HostBlockPair hbp = _mapper.remove(prevPreset, row, bl); hbp.id != kMaxHostInstances)
                        hostRemoveBlockPair(hbp);
                }

                // nothing else to do if block is empty
                if (isNullBlock(defblockdata))
                    continue;

                // otherwise load default plugin
                HostBlockPair hbp = { _mapper.add(prevPreset, row, bl), kMaxHostInstances };
                _host.preload(defblockdata.uri.c_str(), hbp.id);

                if (!defblockdata.enabled)
                {
                    hostBypassBlockPair(hbp, true);
                }

                params.clear();

                for (const Parameter& defparamdata : defblockdata.parameters)
                {
                    if (isNullURI(defparamdata.symbol))
                        break;
                    if ((defparamdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                        continue;
                    if (isEqual(defparamdata.value, defparamdata.meta.defttl))
                        continue;

                    params.push_back({ defparamdata.symbol.c_str(), defparamdata.value });
                }

                for (const Property& defpropdata : defblockdata.properties)
                {
                    if (isNullURI(defpropdata.uri))
                        break;
                    if ((defpropdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
                        continue;
                    if (defpropdata.value == defpropdata.meta.defpath)
                        continue;

                    hostPatchSetBlockPair(hbp, defpropdata);
                }

                // Already "pre-running" now so the preset is all ready for switching back to
                hostPrerunBlockPair(hbp, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, params);
            }
        }

        // ensure necessary dual mono blocks are added
        // FIXME? this makes unnecessary connections for the non-acive preset?
        hostEnsureStereoChain(prevPreset, 0);
    }
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::hostLoadInstance(const Block& blockdata, const uint16_t instance_number, const bool active)
{
    assert(instance_number != kMaxHostInstances);

    if (_host.preload(blockdata.uri.c_str(), instance_number))
    {
        hostSetupInstance(blockdata, instance_number);
        if (active) 
            _host.activate(instance_number, true);
        return true;
    }

    return false;
}

void HostConnector::hostSetupInstance(const Block& blockdata, const uint16_t instance_number)
{
    assert(instance_number != kMaxHostInstances);

    std::vector<flushed_param> params;
    params.reserve(MAX_PARAMS_PER_BLOCK);

    if (!blockdata.enabled)
        _host.bypass(instance_number, true);

    for (const Parameter& paramdata : blockdata.parameters)
    {
        if (isNullURI(paramdata.symbol))
            break;
        if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
            continue;
        if (isNotEqual(paramdata.value, paramdata.meta.defttl))
            params.push_back({ paramdata.symbol.c_str(), paramdata.value });
    }

    _host.pre_run(instance_number, LV2_KXSTUDIO_PROPERTIES_RESET_FULL, params.size(), params.data());

    for (const Property& propdata : blockdata.properties)
    {
        if (isNullURI(propdata.uri))
            break;
        if ((propdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
            continue;
        if (propdata.value != propdata.meta.defpath)
            _host.patch_set(instance_number, propdata.uri.c_str(), propdata.value.c_str());
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostBypassBlockPair(const HostBlockPair& hbp, const bool bypass)
{
    assert(hbp.id != kMaxHostInstances);

    if (hbp.pair != kMaxHostInstances)
    {
        const int16_t instances[2] = { static_cast<int16_t>(hbp.id), static_cast<int16_t>(hbp.pair) };

        _host.multi_bypass(bypass, 2, instances);
    }
    else
    {
        _host.bypass(hbp.id, bypass);
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostRemoveBlockPair(const HostBlockPair& hbp)
{
    assert(hbp.id != kMaxHostInstances);

    if (hbp.pair != kMaxHostInstances)
    {
        const int16_t instances[2] = { static_cast<int16_t>(hbp.id), static_cast<int16_t>(hbp.pair) };

        _host.multi_remove(2, instances);
    }
    else
    {
        _host.remove(hbp.id);
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostPatchSetBlockPair(const HostBlockPair& hbp, const Property& propdata)
{
    assert(hbp.id != kMaxHostInstances);

    _host.patch_set(hbp.id, propdata.uri.c_str(), propdata.value.c_str());

    if (hbp.pair != kMaxHostInstances)
        _host.patch_set(hbp.pair, propdata.uri.c_str(), propdata.value.c_str());
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostParamsFlushBlockPair(const HostBlockPair& hbp,
                                             const uint8_t reset_value,
                                             const std::vector<flushed_param>& params)
{
    assert(hbp.id != kMaxHostInstances);

    if (hbp.pair != kMaxHostInstances)
    {
        const int16_t instances[2] = { static_cast<int16_t>(hbp.id), static_cast<int16_t>(hbp.pair) };

        _host.multi_params_flush(reset_value, params.size(), params.data(), 2, instances);
    }
    else
    {
        _host.params_flush(hbp.id, reset_value, params.size(), params.data());
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostPrerunBlockPair(const HostBlockPair& hbp,
                                        const uint8_t reset_value,
                                        const std::vector<flushed_param>& params)
{
    assert(hbp.id != kMaxHostInstances);

    if (hbp.pair != kMaxHostInstances)
    {
        const int16_t instances[2] = { static_cast<int16_t>(hbp.id), static_cast<int16_t>(hbp.pair) };

        _host.multi_pre_run(reset_value, params.size(), params.data(), 2, instances);
    }
    else
    {
        _host.pre_run(hbp.id, reset_value, params.size(), params.data());
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostDisconnectedCallback()
{
    ok = false;
    _firstboot = true;

    if (_callback != nullptr)
        _callback->hostDisconnectedCallback();
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostFeedbackCallback(const HostFeedbackData& data)
{
    assert_return(_callback != nullptr,);

    HostCallbackData cdata = {};

    switch (data.type)
    {
    case HostFeedbackData::kFeedbackAudioMonitor:
        cdata.type = HostCallbackData::kAudioMonitor;
        cdata.audioMonitor.index = data.audioMonitor.index;
        cdata.audioMonitor.value = data.audioMonitor.value;
        break;

    case HostFeedbackData::kFeedbackCpuLoad:
        cdata.type = HostCallbackData::kCpuLoad;
        cdata.cpuLoad.avg = data.cpuLoad.avg;
        cdata.cpuLoad.max = data.cpuLoad.max;
        cdata.cpuLoad.xruns = data.cpuLoad.xruns;
        break;

    case HostFeedbackData::kFeedbackCpuMonitor:
        assert(data.cpuMonitor.effect_id >= 0);
        assert(data.cpuMonitor.effect_id < MAX_MOD_HOST_PLUGIN_INSTANCES);

        if (const HostBlockAndRow hbar = _mapper.get_block_with_id(_current.preset, data.cpuMonitor.effect_id);
            hbar.row != NUM_BLOCK_CHAIN_ROWS && hbar.block != NUM_BLOCKS_PER_PRESET)
        {
            cdata.type = HostCallbackData::kCpuMonitor;
            cdata.cpuMonitor.row = hbar.row;
            cdata.cpuMonitor.block = hbar.block;
            cdata.cpuMonitor.cpuLoad = data.cpuMonitor.cpu_load;
            break;
        }
        return;

    case HostFeedbackData::kFeedbackLog:
        cdata.type = HostCallbackData::kLog;
        cdata.log.type = data.log.type;
        cdata.log.msg = data.log.msg;
        break;

    case HostFeedbackData::kFeedbackParameterSet:
    case HostFeedbackData::kFeedbackOutputMonitor:
        assert(data.paramSet.effect_id >= 0);
        assert(data.paramSet.effect_id < MAX_MOD_HOST_INSTANCES);

        if (data.paramSet.effect_id >= MAX_MOD_HOST_PLUGIN_INSTANCES)
        {
            cdata.type = HostCallbackData::kToolParameterSet;
            cdata.toolParameterSet.index = data.paramSet.effect_id - MAX_MOD_HOST_PLUGIN_INSTANCES;
            cdata.toolParameterSet.symbol = data.paramSet.symbol;
            cdata.toolParameterSet.value = data.paramSet.value;
        }
        else
        {
            const HostBlockAndRow hbar = _mapper.get_block_with_id(_current.preset, data.paramSet.effect_id);
            if (hbar.row == NUM_BLOCK_CHAIN_ROWS || hbar.block == NUM_BLOCKS_PER_PRESET)
                return;

            if (data.paramSet.symbol[0] == ':')
            {
                // _current.dirty = true;
                // blockdata.enabled = data.paramSet.value < 0.5f;

                // TODO special mod-host values here
                return;
            }
            else
            {
                Block& blockdata = _current.chains[hbar.row].blocks[hbar.block];

                uint8_t p = 0;
                uint8_t size = blockdata.parameters.size();
                for (; p < size; ++p)
                {
                    if (isNullURI(blockdata.parameters[p].symbol))
                        return;
                    if (blockdata.parameters[p].symbol == data.paramSet.symbol)
                        break;
                }

                if (p == size)
                    return;

                if (data.type == HostFeedbackData::kFeedbackParameterSet)
                    _current.dirty = true;

                blockdata.parameters[p].value = data.paramSet.value;

                cdata.type = HostCallbackData::kParameterSet;
                cdata.parameterSet.row = hbar.row;
                cdata.parameterSet.block = hbar.block;
                cdata.parameterSet.index = p;
                cdata.parameterSet.symbol = data.paramSet.symbol;
                cdata.parameterSet.value = data.paramSet.value;
            }
        }
        break;

    case HostFeedbackData::kFeedbackParameterState:
    {
        assert(data.paramState.effect_id >= 0);
        assert(data.paramState.effect_id < MAX_MOD_HOST_INSTANCES);
        assert(data.paramState.value >= Lv2ParameterStateNone && data.paramState.value <= Lv2ParameterStateBlocked);

        bool sendUpdate = false;

        for (uint8_t preset = 0; preset < NUM_PRESETS_PER_BANK; ++preset)
        {
            const HostBlockAndRow hbar = _mapper.get_block_with_id(preset, data.paramState.effect_id);
            if (hbar.row == NUM_BLOCK_CHAIN_ROWS || hbar.block == NUM_BLOCKS_PER_PRESET)
                continue;

            Block& blockdata = preset == _current.preset ? _current.chains[hbar.row].blocks[hbar.block] 
                                                         : _presets[preset].chains[hbar.row].blocks[hbar.block];

            uint8_t p = 0;
            uint8_t size = blockdata.parameters.size();
            for (; p < size; ++p)
            {
                if (isNullURI(blockdata.parameters[p].symbol))
                    p = size;
                if (blockdata.parameters[p].symbol == data.paramState.symbol)
                    break;
            }

            if (p == size)
                break;

            const Lv2ParameterState stateValue = static_cast<Lv2ParameterState>(data.paramState.value);
            blockdata.parameters[p].meta.state = stateValue;

            if (preset != _current.preset)
                break;

            cdata.type = HostCallbackData::kParameterState;
            cdata.parameterState.row = hbar.row;
            cdata.parameterState.block = hbar.block;
            cdata.parameterState.index = p;
            cdata.parameterState.symbol = data.paramState.symbol;
            cdata.parameterState.state = stateValue;
            
            sendUpdate = true;
            break;
        }

        if (!sendUpdate)
            return;
    }
        break;

    case HostFeedbackData::kFeedbackPatchSet:
        assert(data.patchSet.effect_id >= 0);
        assert(data.patchSet.effect_id < MAX_MOD_HOST_INSTANCES);

        if (data.patchSet.effect_id >= MAX_MOD_HOST_PLUGIN_INSTANCES)
        {
            cdata.type = HostCallbackData::kToolPatchSet;
            cdata.toolPatchSet.index = data.patchSet.effect_id - MAX_MOD_HOST_PLUGIN_INSTANCES;
            cdata.toolPatchSet.key = data.patchSet.key;
            cdata.toolPatchSet.type = data.patchSet.type;
            std::memcpy(&cdata.toolPatchSet.data, &data.patchSet.data, sizeof(data.patchSet.data));
        }
        else
        {
            const HostBlockAndRow hbar = _mapper.get_block_with_id(_current.preset, data.paramSet.effect_id);
            if (hbar.row == NUM_BLOCK_CHAIN_ROWS || hbar.block == NUM_BLOCKS_PER_PRESET)
                return;

            cdata.type = HostCallbackData::kPatchSet;
            cdata.patchSet.row = hbar.row;
            cdata.patchSet.block = hbar.block;
            cdata.patchSet.key = data.patchSet.key;
            cdata.patchSet.type = data.patchSet.type;
            std::memcpy(&cdata.patchSet.data, &data.patchSet.data, sizeof(data.patchSet.data));
        }
        break;

    case HostFeedbackData::kFeedbackMidiControlChange:
        assert(data.midiControlChange.channel >= 0);
        assert(data.midiControlChange.channel < 16);
        assert(data.midiControlChange.control >= 0);
        assert(data.midiControlChange.value >= 0);

        cdata.type = HostCallbackData::kMidiControlChange;
        cdata.midiControlChange.channel = data.midiControlChange.channel;
        cdata.midiControlChange.control = data.midiControlChange.control;
        cdata.midiControlChange.value = data.midiControlChange.value;
        break;

    case HostFeedbackData::kFeedbackMidiProgramChange:
        assert(data.midiProgramChange.channel >= 0);
        assert(data.midiProgramChange.channel < 16);
        assert(data.midiProgramChange.program >= 0);

        cdata.type = HostCallbackData::kMidiProgramChange;
        cdata.midiProgramChange.channel = data.midiProgramChange.channel;
        cdata.midiProgramChange.program = data.midiProgramChange.program;
        break;

    default:
        return;
    }

    _callback->hostConnectorCallback(cdata);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::hostReady()
{
#if MONITOR_AUDIO_LEVELS
    ChainRow& chaindata = _current.chains[0];

    const Host::NonBlockingScope hnbs(_host);

    _host.monitor_audio_levels(chaindata.capture[0].c_str(), true);

    if (chaindata.capture[0] != chaindata.capture[1])
        _host.monitor_audio_levels(chaindata.capture[1].c_str(), true);

    _host.monitor_audio_levels(JACK_PLAYBACK_MONITOR_PORT_1, true);

    if constexprstr (std::strcmp(JACK_PLAYBACK_MONITOR_PORT_1, JACK_PLAYBACK_MONITOR_PORT_2) != 0)
        _host.monitor_audio_levels(JACK_PLAYBACK_MONITOR_PORT_2, true);
#endif
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::enableAudioProcessing(const bool enable)
{
    // preallocating some data
    std::vector<int16_t> instances;
    instances.reserve(kMaxHostInstances);

    if (enable)
    {
        // activate all active plugins
        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(_current.chains[row].blocks[bl]))
                    continue;

                const HostBlockPair hbp = _mapper.get(_current.preset, row, bl);

                assert(hbp.id != kMaxHostInstances);

                if (hbp.id != kMaxHostInstances)
                    instances.push_back(hbp.id);

                if (hbp.pair != kMaxHostInstances)
                    instances.push_back(hbp.pair);
            }
        }

        switch (instances.size())
        {
        case 0:
            break;
        case 1:
            _host.activate(instances.front(), true);
            break;
        default:
            _host.multi_activate(true, instances.size(), instances.data());
            break;
        }

        // make connections
        hostEnsureStereoChain(_current.preset, 0);

        _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOnWithFadeIn);
    }
    else 
    {
        // fade out + processing off
        _host.feature_enable(Host::kFeatureProcessing, Host::kProcessingOffWithFadeOut);
        
        // deactivate all active plugins
        for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
        {
            for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            {
                if (isNullBlock(_current.chains[row].blocks[bl]))
                    continue;

                const HostBlockPair hbp = _mapper.get(_current.preset, row, bl);

                assert(hbp.id != kMaxHostInstances);

                if (hbp.id != kMaxHostInstances)
                    instances.push_back(hbp.id);

                if (hbp.pair != kMaxHostInstances)
                    instances.push_back(hbp.pair);
            }
        }

        // prerun all plugins to get complete resetting and to be ready for next activation
        switch (instances.size())
        {
        case 0:
            break;
        case 1:
            _host.activate(instances.front(), false);
            _host.pre_run(instances.front(), LV2_KXSTUDIO_PROPERTIES_RESET_FULL, 0, nullptr);
            break;
        default:
            _host.multi_activate(false, instances.size(), instances.data());
            _host.multi_pre_run(LV2_KXSTUDIO_PROPERTIES_RESET_FULL, 0, nullptr, instances.size(), instances.data());
            break;
        }
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setDirty(const bool dirty)
{
    _current.dirty = dirty;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::setMetadataValue(const uint8_t preset, const std::string& key, const nlohmann::json& value)
{
    if (_current.preset == preset)
    {
        if (_current.metadata[key] != value)
        {
            _current.metadata[key] = value;
            _current.dirty = true;
        }
        return;
    }

    _presets[preset].metadata[key] = value;
    updatePresetMetadataInFile(_presets[preset].filename.c_str(), key, value);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::clearAllSceneData()
{
    bool modified = false;

    for (uint8_t s = 0; s < NUM_SCENES_PER_PRESET; ++s)
    {
        if (_current.scenes[s].state == HostConnector::kSceneUnused)
            continue;
        _current.scenes[s].state = HostConnector::kSceneUnused;
        _current.scenes[s].name.clear();
        modified = true;
    }

    if (_current.defaultScene != 0)
    {
        _current.defaultScene = 0;
        modified = true;
    }

    if (_current.scene != 0)
    {
        _current.scene = 0;
        modified = true;
    }

    _current.scenes[0].state = HostConnector::kSceneInUse;

    if (modified)
        _current.dirty = true;
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::copySceneData(uint8_t orig, uint8_t dest)
{
    assert(orig < NUM_SCENES_PER_PRESET);
    assert(dest < NUM_SCENES_PER_PRESET);
    assert(_current.scenes[orig].state != HostConnector::kSceneUnused);

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
        {
            Block& blockdata(_current.chains[row].blocks[bl]);
            if (isNullBlock(blockdata))
                continue;
            if (blockdata.meta.numParametersInScenes == 0)
                continue;

            if (blockdata.meta.enable.hasScenes)
            {
                blockdata.scenes.enableValues[dest] = blockdata.scenes.enableValues[orig];
                blockdata.scenes.lastSavedEnableValues[dest] = blockdata.scenes.enableValues[orig];
            }

            for (Parameter& paramdata : blockdata.parameters)
            {
                if (isNullURI(paramdata.symbol))
                    break;
                if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
                    continue;
                if ((paramdata.meta.flags & Lv2ParameterInScene) == 0)
                    continue;

                paramdata.scenes.values[dest] = paramdata.scenes.values[orig];
                paramdata.scenes.lastSavedValues[dest] = paramdata.scenes.values[orig];
            }
        }
    }
}

void HostConnector::initBlock(HostConnector::Block& blockdata,
                              const std::shared_ptr<const Lv2Plugin>& plugin,
                              const uint8_t numInputs,
                              const uint8_t numOutputs,
                              const uint8_t numSideInputs,
                              const uint8_t numSideOutputs) const
{
    assert(plugin != nullptr);

    blockdata.enabled = true;
    blockdata.uri = plugin->uri;
    blockdata.quickpotSymbol.clear();
    blockdata.plugin = plugin;

    blockdata.meta.enable.changesNotSavedToPreset = false;
    blockdata.meta.enable.hasScenes = false;
    blockdata.meta.enable.hwbinding = UINT8_MAX;
    blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
    blockdata.meta.flags = plugin->flags;
    blockdata.meta.quickpotIndex = 0;
    blockdata.meta.numParametersInScenes = 0;
    blockdata.meta.numInputs = numInputs;
    blockdata.meta.numOutputs = numOutputs;
    blockdata.meta.numSideInputs = numSideInputs;
    blockdata.meta.numSideOutputs = numSideOutputs;
    blockdata.meta.name = plugin->name;
    blockdata.meta.abbreviation = plugin->abbreviation;
    blockdata.meta.category = plugin->category;

    blockdata.parameterSymbolToIndexMap.clear();
    blockdata.propertyURIToIndexMap.clear();

    uint8_t numParams = 0;

    const auto handleLv2Port = [&blockdata, &numParams](const Lv2Port& port)
    {
        if ((port.flags & Lv2PortIsControl) == 0)
            return;

        switch (port.designation)
        {
        case kLv2DesignationNone:
            break;
        case kLv2DesignationEnabled:
        case kLv2DesignationBPM:
        case kLv2DesignationReset:
            // skip parameter
            return;
        case kLv2DesignationQuickPot:
            blockdata.quickpotSymbol = port.symbol;
            blockdata.meta.quickpotIndex = numParams;
            break;
        }

        blockdata.parameterSymbolToIndexMap[port.symbol] = numParams;

        blockdata.parameters[numParams++] = {
            .symbol = port.symbol,
            .value = port.def,
            .meta = {
                .flags = port.flags,
                .designation = port.designation,
                .hwbinding = UINT8_MAX,
                .tempSceneState = kTemporarySceneNone,
                .state = Lv2ParameterStateNone,
                .def = port.def,
                .min = port.min,
                .max = port.max,
                .defttl = port.def,
                .name = port.name,
                .shortname = port.shortname,
                .unit = port.unit,
                .scalePoints = port.scalePoints,
            },
            .scenes = {
            },
        };
    };

    try {
        const std::list<Lv2Port>& ports = virtualParameters.at(blockdata.uri);
        assert(! ports.empty());

        for (const Lv2Port& port : ports)
        {
            assert(!port.symbol.empty());
            assert(port.symbol[0] == ':');

            handleLv2Port(port);

            if (numParams == MAX_PARAMS_PER_BLOCK)
                break;
        }

        assert(numParams != 0);
        assert(blockdata.parameters[0].symbol[0] == ':');
    } catch (...) {}

    for (const Lv2Port& port : plugin->ports)
    {
        assert(!port.symbol.empty());
        assert(port.symbol[0] != ':');

        handleLv2Port(port);

        if (numParams == MAX_PARAMS_PER_BLOCK)
            break;
    }

    uint8_t numProps = 0;
    for (const Lv2Property& prop : plugin->properties)
    {
        blockdata.propertyURIToIndexMap[prop.uri] = numProps;

        blockdata.properties[numProps++] = {
            .uri = prop.uri,
            .value = {},
            .meta = {
                .flags = prop.flags,
                .def = prop.def,
                .min = prop.min,
                .max = prop.max,
                .defpath = prop.defpath,
                .name = prop.name,
                .shortname = prop.shortname,
            },
        };

        if (numProps == MAX_PARAMS_PER_BLOCK)
            break;
    }

    if (blockdata.quickpotSymbol.empty() && numParams != 0)
    {
        for (uint8_t p = 0; p < numParams; ++p)
        {
            if ((blockdata.parameters[p].meta.flags & Lv2ParameterNotAllowedInQuickPot) != 0)
                continue;
            blockdata.quickpotSymbol = blockdata.parameters[p].symbol;
            blockdata.meta.quickpotIndex = p;
            break;
        }
    }

    for (uint8_t p = numParams; p < MAX_PARAMS_PER_BLOCK; ++p)
    {
        Parameter& paramdata = blockdata.parameters[p];
        resetParameter(paramdata);
    }

    for (uint8_t p = numProps; p < MAX_PARAMS_PER_BLOCK; ++p)
        resetProperty(blockdata.properties[p]);

    // override defaults from user
    const std::string defdir = getDefaultPluginBundleForBlock(blockdata);

   #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
    if (std::filesystem::exists(defdir))
    {
        const std::unordered_map<std::string, float> statemap
            = lv2world.loadPluginState((defdir + "/default.ttl").c_str());

        for (const auto& state : statemap)
        {
            const std::string symbol = state.first;
            const float value = state.second;

            if (blockdata.parameterSymbolToIndexMap.find(symbol) == blockdata.parameterSymbolToIndexMap.end())
            {
                mod_log_warn("initBlock(): state param with '%s' symbol does not exist in plugin", symbol.c_str());
                continue;
            }

            const uint8_t paramIndex = blockdata.parameterSymbolToIndexMap[symbol];
            Parameter& paramdata = blockdata.parameters[paramIndex];

            if (isNullURI(paramdata.symbol))
                continue;
            if ((paramdata.meta.flags & (Lv2ParameterNotAllowedToChange|Lv2ParameterChangesNotSavedToPreset)) != 0)
                continue;
            if (paramdata.meta.state == Lv2ParameterStateBlocked)
                continue;

            // ignore potentially unsafe default values from user defaults
            // for parameters that may update to blocked state right after initialization
            if ((paramdata.meta.flags & Lv2ParameterMayUpdateBlockedState) != 0)
            {
                paramdata.value = paramdata.meta.def = paramdata.meta.defttl;
                continue;
            }

            paramdata.value = paramdata.meta.def = value;
        }

        // TODO handle properties

        std::ifstream f(defdir + "/defaults.json");
        nlohmann::json j;
        std::string jquickpot;

        try {
            j = nlohmann::json::parse(f);
            jquickpot = j["quickpot"].get<std::string>();
        } catch (const std::exception& e) {
            mod_log_warn("failed to parse block defaults: %s", e.what());
        } catch (...) {
            mod_log_warn("failed to parse block defaults: unknown exception");
        }

        if (! jquickpot.empty())
        {
            for (uint8_t p = 0; p < numParams; ++p)
            {
                if (blockdata.parameters[p].symbol == jquickpot)
                {
                    blockdata.quickpotSymbol = jquickpot;
                    blockdata.meta.quickpotIndex = p;
                    break;
                }
            }
        }
    }
   #endif

    blockdata.scenes.enableValues.fill(true);
    blockdata.scenes.lastSavedEnableValues.fill(true);

    for (Parameter& paramdata : blockdata.parameters)
    {
        if (isNullURI(paramdata.symbol))
            break;
        paramdata.scenes.values.fill(paramdata.value);
        paramdata.scenes.lastSavedValues.fill(paramdata.value);
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::applyBlockData(Block& blockdata, const BlockData& blockdataSrc)
{
    blockdata.enabled = blockdataSrc.enabled;
    blockdata.scenes.enableValues.fill(blockdataSrc.enabled);
    blockdata.scenes.lastSavedEnableValues.fill(blockdataSrc.enabled);

    if (! blockdataSrc.quickpotSymbol.empty())
    {
        const auto it = blockdata.parameterSymbolToIndexMap.find(blockdataSrc.quickpotSymbol);

        if (it != blockdata.parameterSymbolToIndexMap.end() &&
            (blockdata.parameters[it->second].meta.flags & Lv2ParameterNotAllowedInQuickPot) == 0)
        {
            blockdata.quickpotSymbol = blockdataSrc.quickpotSymbol;
            blockdata.meta.quickpotIndex = it->second;
        }
    }

    for (const auto& [symbol, value] : blockdataSrc.parameters)
    {
        const auto it = blockdata.parameterSymbolToIndexMap.find(symbol);
        if (it == blockdata.parameterSymbolToIndexMap.end())
            continue;

        Parameter& paramdata = blockdata.parameters[it->second];
        if ((paramdata.meta.flags & Lv2ParameterNotAllowedToChange) != 0)
            continue;

        paramdata.value = std::clamp(value, paramdata.meta.min, paramdata.meta.max);
        paramdata.scenes.values.fill(paramdata.value);
        paramdata.scenes.lastSavedValues.fill(paramdata.value);
    }

    for (const auto& [uri, value] : blockdataSrc.properties)
    {
        const auto it = blockdata.propertyURIToIndexMap.find(uri);
        if (it == blockdata.propertyURIToIndexMap.end())
            continue;

        Property& propdata = blockdata.properties[it->second];
        if ((propdata.meta.flags & Lv2PropertyNotAllowedToChange) != 0)
            continue;

        propdata.value = value;
    }
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::resetBlock(Block& blockdata)
{
    blockdata.enabled = false;
    blockdata.uri.clear();
    blockdata.quickpotSymbol.clear();
    blockdata.plugin.reset();
    blockdata.meta.enable.changesNotSavedToPreset = false;
    blockdata.meta.enable.hasScenes = false;
    blockdata.meta.enable.hwbinding = UINT8_MAX;
    blockdata.meta.enable.tempSceneState = kTemporarySceneNone;
    blockdata.meta.flags = 0;
    blockdata.meta.quickpotIndex = 0;
    blockdata.meta.numParametersInScenes = 0;
    blockdata.meta.numInputs = 0;
    blockdata.meta.numOutputs = 0;
    blockdata.meta.numSideInputs = 0;
    blockdata.meta.numSideOutputs = 0;
    blockdata.meta.name.clear();
    blockdata.meta.abbreviation.clear();
    blockdata.meta.category = kLv2CategoryNone;

    for (Parameter& paramdata : blockdata.parameters)
        resetParameter(paramdata);

    for (Property& propdata : blockdata.properties)
        resetProperty(propdata);

    blockdata.scenes.enableValues.fill(false);
    blockdata.scenes.lastSavedEnableValues.fill(false);
}

// --------------------------------------------------------------------------------------------------------------------

void HostConnector::resetPreset(Preset& preset)
{
    preset.uuid = generateUUID();
    preset.scene = 0;
    preset.name.clear();
    preset.background.color = 0;
    preset.background.style.clear();
    preset.metadata.clear();

    for (uint8_t row = 0; row < NUM_BLOCK_CHAIN_ROWS; ++row)
    {
        if (row != 0)
        {
            preset.chains[row].capture.fill({});
            preset.chains[row].playback.fill({});
        }

        preset.chains[row].captureId.fill(kMaxHostInstances);
        preset.chains[row].playbackId.fill(kMaxHostInstances);

        for (uint8_t bl = 0; bl < NUM_BLOCKS_PER_PRESET; ++bl)
            resetBlock(preset.chains[row].blocks[bl]);
    }

    for (uint8_t hwid = 0; hwid < NUM_BINDING_ACTUATORS; ++hwid)
    {
        preset.bindings[hwid].name.clear();
        preset.bindings[hwid].parameters.clear();
        preset.bindings[hwid].value = 0.0;
    }

    preset.scenes[0].state = HostConnector::kSceneInUse;
    preset.scenes[0].name.clear();

    for (uint8_t s = 1; s < NUM_SCENES_PER_PRESET; ++s)
    {
        preset.scenes[s].state = HostConnector::kSceneUnused;
        preset.scenes[s].name.clear();
    }
}

void HostConnector::resetPresetPorts(Preset& preset, const bool usingDefault)
{
    if (usingDefault)
    {
        preset.chains[0].capture[0] = JACK_CAPTURE_PORT_1;
        preset.chains[0].capture[1] = JACK_CAPTURE_PORT_2;
        preset.chains[0].playback[0] = JACK_PLAYBACK_PORT_1;
        preset.chains[0].playback[1] = JACK_PLAYBACK_PORT_2;
    }
    else
    {
        preset.chains[0].capture = _current.chains[0].capture;
        preset.chains[0].playback = _current.chains[0].playback;
    }
}

void HostConnector::setEnableChangesNotSavedToPreset(Block& blockdata, const bool changesNotSavedToPreset)
{
    if (!changesNotSavedToPreset)
    {
        blockdata.meta.enable.changesNotSavedToPreset = false;
        return;
    }

    blockdata.meta.enable.changesNotSavedToPreset = true;

    // clear Scenes
    if (blockdata.meta.enable.hasScenes)
    {
        --blockdata.meta.numParametersInScenes;
        blockdata.meta.enable.hasScenes = false;
    }
    // blockdata.scenes.enableValues.fill(blockdata.enabled);
    // blockdata.scenes.lastSavedEnableValues.fill(blockdata.enabled);
}

void HostConnector::setParamChangesNotSavedToPreset(Block& blockdata,
                                                    const uint8_t paramIndex,
                                                    const bool changesNotSavedToPreset)
{
    Parameter& paramdata(blockdata.parameters[paramIndex]);

    if (!changesNotSavedToPreset)
    {
        paramdata.meta.flags &= ~Lv2ParameterChangesNotSavedToPreset;
        return;
    }

    paramdata.meta.flags |= Lv2ParameterChangesNotSavedToPreset;

    // clear Scenes
    if ((paramdata.meta.flags & Lv2ParameterInScene) != 0)
    {
        --blockdata.meta.numParametersInScenes;
        paramdata.meta.flags &= ~Lv2ParameterInScene;
    }
    // paramdata.scenes.values.fill(paramdata.value);
    // paramdata.scenes.lastSavedValues.fill(paramdata.value);
}

// --------------------------------------------------------------------------------------------------------------------

bool HostConnector::shouldBlockBeStereo(const HostConnector::ChainRow& chaindata,
                                        const uint8_t preset,
                                        const uint8_t row,
                                        const uint8_t block)
{
    assert(block <= NUM_BLOCKS_PER_PRESET);

    if (chaindata.capture[0] != chaindata.capture[1])
        return true;

    // check if previous block in stereo out or a dual mono pair
    for (uint8_t bl = block - 1; bl != UINT8_MAX; --bl)
    {
        if (isNullBlock(chaindata.blocks[bl]))
            continue;
        if (chaindata.blocks[bl].meta.numOutputs == 2 || 
            (_mapper.get(preset, row, bl).pair != kMaxHostInstances))
            return true;
    }

    return false;
}

// --------------------------------------------------------------------------------------------------------------------

HostConnector::NonBlockingScope::NonBlockingScope(HostConnector& hostconn) : hnbs(hostconn._host) {}

// --------------------------------------------------------------------------------------------------------------------

HostConnector::NonBlockingScopeWithAudioFades::NonBlockingScopeWithAudioFades(HostConnector& hostconn)
    : hnbs(hostconn._host) {}

// --------------------------------------------------------------------------------------------------------------------
