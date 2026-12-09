// SPDX-FileCopyrightText: 2024-2026 Filipe Coelho <falktx@darkglass.com>
// SPDX-License-Identifier: ISC

#define MOD_LOG_GROUP "lv2"

#include "lv2.hpp"
#include "utils.hpp"
#include "sha1/sha1.h"

#include "darkglass-lv2-extensions/dg-custom-styling.lv2/custom-styling.h"
#include "darkglass-lv2-extensions/dg-license.lv2/license.h"
#include "darkglass-lv2-extensions/dg-properties.lv2/properties.h"
#include "kxstudio-lv2-extensions/kx-properties.lv2/props.h"
#include "mod-lv2-extensions/mod.lv2/mod.h"
#include "mod-lv2-extensions/mod-license.lv2/mod-license.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <filesystem>
#include <list>
#include <map>

#ifdef MOD_CONNECTOR_SERIALIZED_LV2_DATA
#include "json.hpp"
#else
#include <lilv/lilv.h>
#endif

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#ifdef _DARKGLASS_DEVICE_PABLITO
#include <sys/resource.h>
#endif

#include <lv2/atom/atom.h>
#include <lv2/morph/morph.h>
#include <lv2/patch/patch.h>
#include <lv2/port-props/port-props.h>
#include <lv2/presets/presets.h>
#include <lv2/state/state.h>
#include <lv2/time/time.h>
#include <lv2/units/units.h>

// Fix compatibility with old LV2 versions which don't provide these properties
#ifndef LV2_CORE__Parameter
#define LV2_CORE__Parameter LV2_CORE_PREFIX "Parameter"
#endif

#ifndef LV2_CORE__enabled
#define LV2_CORE__enabled LV2_CORE_PREFIX "enabled"
#endif

#ifndef LV2_CORE__isSideChain
#define LV2_CORE__isSideChain LV2_CORE_PREFIX "isSideChain"
#endif

#ifndef LV2_CORE__shortName
#define LV2_CORE__shortName LV2_CORE_PREFIX "shortName"
#endif

#if !(defined(MOD_CONNECTOR_SERIALIZED_LV2_DATA) || defined(__EMSCRIPTEN__))
#define MOD_CONNECTOR_LV2_BG_LOADING
#include <pthread.h>
// time in milliseconds given to background thread between loading iterations
#ifndef MOD_CONNECTOR_LV2_BG_LOADING_IDLE_TIME
#define MOD_CONNECTOR_LV2_BG_LOADING_IDLE_TIME 100
#endif
#endif

// --------------------------------------------------------------------------------------------------------------------
// compatibility functions

#ifdef _WIN32
static char* realpath(const char* const name, char* const resolved)
{
    if (name == nullptr)
        return nullptr;

    if (_access(name, 4) != 0)
        return nullptr;

    char* retname = nullptr;

    if ((retname = resolved) == nullptr)
        retname = static_cast<char*>(malloc(PATH_MAX + 2));

    if (retname == nullptr)
        return nullptr;

    return _fullpath(retname, name, PATH_MAX);
}
#endif

// --------------------------------------------------------------------------------------------------------------------
// get license keys directory
// NOTE: returned value always has path separator as the last character

static std::string _keysdir()
{
    if (const char* const keysdir = std::getenv("MOD_KEYS_PATH"))
    {
        assert(*keysdir != '\0');
        assert(keysdir[std::strlen(keysdir) - 1] == PATH_SEP_CHAR);
        return keysdir;
    }

    return homedir() + "keys" PATH_SEP_STR;
}

// --------------------------------------------------------------------------------------------------------------------
// adjust bundle safely to lilv, as it wants the last character as the separator
// this also ensures paths are always written the same way
// NOTE: returned value must not be freed or cached

static const char* _realpath_with_terminator(const char* const bundle)
{
    static char _tmppath[PATH_MAX + 2];
    char* const bundlepath = realpath(bundle, _tmppath);

    if (bundlepath == nullptr)
        return nullptr;

    const size_t bundlepathsize = std::strlen(bundlepath);

    if (bundlepathsize <= 1)
        return nullptr;

    if (bundlepath[bundlepathsize] != PATH_SEP_CHAR)
    {
        bundlepath[bundlepathsize] = PATH_SEP_CHAR;
        bundlepath[bundlepathsize + 1] = '\0';
    }

    return bundlepath;
}

// --------------------------------------------------------------------------------------------------------------------
// check if resource path is valid (user plugins must be self-contained)
// NOTE bundlepath must terminate with path separator

bool _is_valid_resource_path(const std::string& path, const std::string& bundlepath)
{
    return std::strncmp(path.c_str(), "/usr/lib/lv2", 12) == 0 || path_contains(path, bundlepath);
}

// --------------------------------------------------------------------------------------------------------------------
// hash the contents of a string

static std::string _sha1(const char* const cstring)
{
    sha1nfo s;
    sha1_init(&s);
    sha1_write(&s, cstring, strlen(cstring));

    char hashdec[HASH_LENGTH * 2 + 1];

    uint8_t* const hashenc = sha1_result(&s);
    for (int i = 0; i < HASH_LENGTH; i++)
        snprintf(hashdec + (i * 2), 3, "%02x", hashenc[i]);
    hashdec[HASH_LENGTH * 2] = '\0';

    return hashdec;
}

// --------------------------------------------------------------------------------------------------------------------
// millisecond sleep

static void msleep(const unsigned int time)
{
   #ifdef _WIN32
    Sleep(time);
   #else
    usleep(time * 1000);
   #endif
}

#ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
// --------------------------------------------------------------------------------------------------------------------
// proper lilv_file_uri_parse function that returns absolute paths

static char* _lilv_file_abspath(const LilvNode* const node)
{
    assert(lilv_node_is_uri(node));

    if (char* const lilvpath = lilv_file_uri_parse(lilv_node_as_uri(node), nullptr))
    {
        char* const ret = realpath(lilvpath, nullptr);
        lilv_free(lilvpath);
        return ret;
    }

    return nullptr;
}

// --------------------------------------------------------------------------------------------------------------------

struct Lv2NamespaceDefinitions {
    LilvNode* const darkglass_abbreviation;
    LilvNode* const darkglass_blockImageOff;
    LilvNode* const darkglass_blockImageOn;
    LilvNode* const darkglass_betterSuitedFor;
    LilvNode* const darkglass_license_interface;
    LilvNode* const darkglass_license_uri;
    LilvNode* const dgcs_about;
    LilvNode* const dgcs_alignment;
    LilvNode* const dgcs_background;
    LilvNode* const dgcs_backgroundScenes;
    LilvNode* const dgcs_blockImage;
    LilvNode* const dgcs_blockSettings;
    LilvNode* const dgcs_blocked;
    LilvNode* const dgcs_buttonBack;
    LilvNode* const dgcs_buttonClose;
    LilvNode* const dgcs_buttonMore;
    LilvNode* const dgcs_buttonRemove;
    LilvNode* const dgcs_buttonSwap;
    LilvNode* const dgcs_bypass;
    LilvNode* const dgcs_control;
    LilvNode* const dgcs_fader;
    LilvNode* const dgcs_font;
    LilvNode* const dgcs_height;
    LilvNode* const dgcs_inUse;
    LilvNode* const dgcs_inactive;
    LilvNode* const dgcs_knob;
    LilvNode* const dgcs_list;
    LilvNode* const dgcs_listWith2Slots;
    LilvNode* const dgcs_listWith3Slots;
    LilvNode* const dgcs_meter;
    LilvNode* const dgcs_offsetX;
    LilvNode* const dgcs_offsetY;
    LilvNode* const dgcs_paginationButton;
    LilvNode* const dgcs_paginationDots;
    LilvNode* const dgcs_parameterStartPadding;
    LilvNode* const dgcs_parameters;
    LilvNode* const dgcs_path;
    LilvNode* const dgcs_sceneControlActiveScene;
    LilvNode* const dgcs_sceneControlAllScenes;
    LilvNode* const dgcs_size;
    LilvNode* const dgcs_style;
    LilvNode* const dgcs_templatesButton;
    LilvNode* const dgcs_toggle;
    LilvNode* const dgcs_topBar;
    LilvNode* const dgcs_topBarBlockName;
    LilvNode* const dgcs_topBarButtons;
    LilvNode* const dgcs_topBarSceneControl;
    LilvNode* const dgcs_unavailable;
    LilvNode* const dgcs_width;
    LilvNode* const dgcs_x;
    LilvNode* const dgcs_y;
    LilvNode* const lv2core_default;
    LilvNode* const lv2core_designation;
    LilvNode* const lv2core_index;
    LilvNode* const lv2core_minimum;
    LilvNode* const lv2core_maximum;
    LilvNode* const lv2core_microVersion;
    LilvNode* const lv2core_minorVersion;
    LilvNode* const lv2core_portProperty;
    LilvNode* const lv2core_shortName;
    LilvNode* const lv2core_symbol;
    LilvNode* const mod_releaseNumber;
    LilvNode* const modlicense_interface;
    LilvNode* const patch_readable;
    LilvNode* const patch_writable;
    LilvNode* const pset_Preset;
    LilvNode* const rdf_type;
    LilvNode* const rdfs_comment;
    LilvNode* const rdfs_label;
    LilvNode* const rdfs_range;
    LilvNode* const state_state;
    LilvNode* const units_unit;

    Lv2NamespaceDefinitions(LilvWorld* const world)
        : darkglass_abbreviation(lilv_new_uri(world, LV2_DARKGLASS_PROPERTIES__abbreviation)),
          darkglass_blockImageOff(lilv_new_uri(world, LV2_DARKGLASS_PROPERTIES__blockImageOff)),
          darkglass_blockImageOn(lilv_new_uri(world, LV2_DARKGLASS_PROPERTIES__blockImageOn)),
          darkglass_betterSuitedFor(lilv_new_uri(world, LV2_DARKGLASS_PROPERTIES__betterSuitedFor)),
          darkglass_license_interface(lilv_new_uri(world, DARKGLASS_LICENSE__interface)),
          darkglass_license_uri(lilv_new_uri(world, DARKGLASS_LICENSE__uri)),
          dgcs_about(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__about)),
          dgcs_alignment(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__alignment)),
          dgcs_background(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__background)),
          dgcs_backgroundScenes(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__backgroundScenes)),
          dgcs_blockImage(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__blockImage)),
          dgcs_blockSettings(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__blockSettings)),
          dgcs_blocked(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__blocked)),
          dgcs_buttonBack(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__buttonBack)),
          dgcs_buttonClose(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__buttonClose)),
          dgcs_buttonMore(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__buttonMore)),
          dgcs_buttonRemove(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__buttonRemove)),
          dgcs_buttonSwap(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__buttonSwap)),
          dgcs_bypass(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__bypass)),
          dgcs_control(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__control)),
          dgcs_fader(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__fader)),
          dgcs_font(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__font)),
          dgcs_height(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__height)),
          dgcs_inUse(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__inUse)),
          dgcs_inactive(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__inactive)),
          dgcs_knob(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__knob)),
          dgcs_list(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__list)),
          dgcs_listWith2Slots(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__listWith2Slots)),
          dgcs_listWith3Slots(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__listWith3Slots)),
          dgcs_meter(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__meter)),
          dgcs_offsetX(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__offsetX)),
          dgcs_offsetY(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__offsetY)),
          dgcs_paginationButton(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__paginationButton)),
          dgcs_paginationDots(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__paginationDots)),
          dgcs_parameterStartPadding(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__parameterStartPadding)),
          dgcs_parameters(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__parameters)),
          dgcs_path(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__path)),
          dgcs_sceneControlActiveScene(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__sceneControlActiveScene)),
          dgcs_sceneControlAllScenes(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__sceneControlAllScenes)),
          dgcs_size(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__size)),
          dgcs_style(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__style)),
          dgcs_templatesButton(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__templatesButton)),
          dgcs_toggle(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__toggle)),
          dgcs_topBar(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__topBar)),
          dgcs_topBarBlockName(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__topBarBlockName)),
          dgcs_topBarButtons(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__topBarButtons)),
          dgcs_topBarSceneControl(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__topBarSceneControl)),
          dgcs_unavailable(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__unavailable)),
          dgcs_width(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__width)),
          dgcs_x(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__x)),
          dgcs_y(lilv_new_uri(world, LV2_DARKGLASS_CUSTOM_STYLING__y)),
          lv2core_default(lilv_new_uri(world, LV2_CORE__default)),
          lv2core_designation(lilv_new_uri(world, LV2_CORE__designation)),
          lv2core_index(lilv_new_uri(world, LV2_CORE__index)),
          lv2core_minimum(lilv_new_uri(world, LV2_CORE__minimum)),
          lv2core_maximum(lilv_new_uri(world, LV2_CORE__maximum)),
          lv2core_microVersion(lilv_new_uri(world, LV2_CORE__microVersion)),
          lv2core_minorVersion(lilv_new_uri(world, LV2_CORE__minorVersion)),
          lv2core_portProperty(lilv_new_uri(world, LV2_CORE__portProperty)),
          lv2core_shortName(lilv_new_uri(world, LV2_CORE__shortName)),
          lv2core_symbol(lilv_new_uri(world, LV2_CORE__symbol)),
          mod_releaseNumber(lilv_new_uri(world, LV2_MOD__releaseNumber)),
          modlicense_interface(lilv_new_uri(world, MOD_LICENSE__interface)),
          patch_readable(lilv_new_uri(world, LV2_PATCH__readable)),
          patch_writable(lilv_new_uri(world, LV2_PATCH__writable)),
          pset_Preset(lilv_new_uri(world, LV2_PRESETS__Preset)),
          rdf_type(lilv_new_uri(world, LILV_NS_RDF "type")),
          rdfs_comment(lilv_new_uri(world, LILV_NS_RDFS "comment")),
          rdfs_label(lilv_new_uri(world, LILV_NS_RDFS "label")),
          rdfs_range(lilv_new_uri(world, LILV_NS_RDFS "range")),
          state_state(lilv_new_uri(world, LV2_STATE__state)),
          units_unit(lilv_new_uri(world, LV2_UNITS__unit))
    {
    }

    void free() const
    {
        lilv_node_free(darkglass_abbreviation);
        lilv_node_free(darkglass_blockImageOff);
        lilv_node_free(darkglass_blockImageOn);
        lilv_node_free(darkglass_betterSuitedFor);
        lilv_node_free(darkglass_license_interface);
        lilv_node_free(darkglass_license_uri);
        lilv_node_free(dgcs_about);
        lilv_node_free(dgcs_alignment);
        lilv_node_free(dgcs_background);
        lilv_node_free(dgcs_backgroundScenes);
        lilv_node_free(dgcs_blockImage);
        lilv_node_free(dgcs_blockSettings);
        lilv_node_free(dgcs_blocked);
        lilv_node_free(dgcs_buttonBack);
        lilv_node_free(dgcs_buttonClose);
        lilv_node_free(dgcs_buttonMore);
        lilv_node_free(dgcs_buttonRemove);
        lilv_node_free(dgcs_buttonSwap);
        lilv_node_free(dgcs_bypass);
        lilv_node_free(dgcs_control);
        lilv_node_free(dgcs_font);
        lilv_node_free(dgcs_fader);
        lilv_node_free(dgcs_height);
        lilv_node_free(dgcs_inUse);
        lilv_node_free(dgcs_inactive);
        lilv_node_free(dgcs_knob);
        lilv_node_free(dgcs_list);
        lilv_node_free(dgcs_listWith2Slots);
        lilv_node_free(dgcs_listWith3Slots);
        lilv_node_free(dgcs_meter);
        lilv_node_free(dgcs_offsetX);
        lilv_node_free(dgcs_offsetY);
        lilv_node_free(dgcs_paginationButton);
        lilv_node_free(dgcs_paginationDots);
        lilv_node_free(dgcs_parameterStartPadding);
        lilv_node_free(dgcs_parameters);
        lilv_node_free(dgcs_path);
        lilv_node_free(dgcs_sceneControlActiveScene);
        lilv_node_free(dgcs_sceneControlAllScenes);
        lilv_node_free(dgcs_size);
        lilv_node_free(dgcs_style);
        lilv_node_free(dgcs_templatesButton);
        lilv_node_free(dgcs_toggle);
        lilv_node_free(dgcs_topBar);
        lilv_node_free(dgcs_topBarBlockName);
        lilv_node_free(dgcs_topBarButtons);
        lilv_node_free(dgcs_topBarSceneControl);
        lilv_node_free(dgcs_unavailable);
        lilv_node_free(dgcs_width);
        lilv_node_free(dgcs_x);
        lilv_node_free(dgcs_y);
        lilv_node_free(lv2core_default);
        lilv_node_free(lv2core_designation);
        lilv_node_free(lv2core_index);
        lilv_node_free(lv2core_minimum);
        lilv_node_free(lv2core_maximum);
        lilv_node_free(lv2core_microVersion);
        lilv_node_free(lv2core_minorVersion);
        lilv_node_free(lv2core_portProperty);
        lilv_node_free(lv2core_shortName);
        lilv_node_free(lv2core_symbol);
        lilv_node_free(mod_releaseNumber);
        lilv_node_free(modlicense_interface);
        lilv_node_free(patch_readable);
        lilv_node_free(patch_writable);
        lilv_node_free(pset_Preset);
        lilv_node_free(rdf_type);
        lilv_node_free(rdfs_comment);
        lilv_node_free(rdfs_label);
        lilv_node_free(rdfs_range);
        lilv_node_free(state_state);
        lilv_node_free(units_unit);
    }
};
#endif

// --------------------------------------------------------------------------------------------------------------------

#ifdef MOD_CONNECTOR_LV2_BG_LOADING
struct pthread_mutex_guard {
    pthread_mutex_t& mutex;

    explicit pthread_mutex_guard(pthread_mutex_t& m)
        : mutex(m)
    {
        pthread_mutex_lock(&mutex);
    }

    ~pthread_mutex_guard()
    {
        pthread_mutex_unlock(&mutex);
    }
};
#endif

// --------------------------------------------------------------------------------------------------------------------

struct Lv2World::Impl
{
    Impl(std::string& last_error_)
        : last_error(last_error_)
    {
      #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
       #ifdef LILV_OPTION_OBJECT_INDEX
        lilv_world_set_option(world, LILV_OPTION_OBJECT_INDEX, nullptr);
       #endif
        lilv_world_load_all(world);

        plugins = lilv_world_get_all_plugins(world);
        pluginURIs.reserve(lilv_plugins_size(plugins));

        LILV_FOREACH(plugins, it, plugins)
        {
            const LilvPlugin* const p = lilv_plugins_get(plugins, it);

            const std::string uri(lilv_node_as_uri(lilv_plugin_get_uri(p)));
            pluginURIs.emplace_back(uri);
            pluginsCache[uri] = {};

            if (char* const lilvparsed = _lilv_file_abspath(lilv_plugin_get_bundle_uri(p)))
            {
                if (const char* const bundlepath = _realpath_with_terminator(lilvparsed))
                {
                    const std::string bundlestr = bundlepath;

                    if (std::find(bundles.begin(), bundles.end(), bundlestr) == bundles.end())
                        bundles.push_back(bundlestr);
                }

                std::free(lilvparsed);
            }
        }
      #endif

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        // create a priority-inversion recursive mutex
        // this way the thread can be low-priority and gets temporarily raised to normal priority as needed
        {
            pthread_mutexattr_t attr;
            pthread_mutexattr_init(&attr);
            pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
            pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
            pthread_mutex_init(&bgLoadingMutex, &attr);
            pthread_mutexattr_destroy(&attr);
        }

        pthread_create(&bgLoadingThread,
                       nullptr,
                       [](void* const data) -> void*
                       {
                          #ifdef _DARKGLASS_DEVICE_PABLITO
                           // low priority
                           setpriority(PRIO_PROCESS, gettid(), 10);
                          #endif
                           static_cast<Impl*>(data)->bgLoadingRun();
                           return nullptr;
                       },
                       this);
       #endif
    }

    ~Impl()
    {
       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        bgLoadingActive = false;
        pthread_mutex_lock(&bgLoadingMutex);
        pthread_join(bgLoadingThread, nullptr);
        pthread_mutex_unlock(&bgLoadingMutex);
        pthread_mutex_destroy(&bgLoadingMutex);
       #endif

        pluginsCache.clear();

       #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
        ns.free();
        lilv_world_free(world);
       #endif
    }

    // ----------------------------------------------------------------------------------------------------------------

    uint32_t getPluginCount() const noexcept
    {
        return pluginURIs.size();
    }

    const std::string& getPluginURI(const uint32_t index) const noexcept
    {
        return pluginURIs[index];
    }

    std::shared_ptr<const Lv2Plugin> getPluginByIndex(const uint32_t index)
    {
        assert(index < getPluginCount());

        return getPluginByURI(pluginURIs[index].c_str());
    }

    std::shared_ptr<const Lv2Plugin> getPluginByURI(const char* const uri)
    {
        assert(uri != nullptr && *uri != '\0');

        if (pluginsCache.find(uri) != pluginsCache.cend())
        {
            if (PluginCache& cache = pluginsCache[uri]; cache.plugin != nullptr)
                return cache.plugin;
        }

      #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
        std::string bundlepath;
        const LilvPlugin* plugin;

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        if (LilvNode* const urinode = lilv_new_uri(world, uri))
        {
            plugin = lilv_plugins_get_by_uri(plugins, urinode);
            lilv_node_free(urinode);

            if (plugin == nullptr)
            {
                last_error = "Invalid Plugin";
                return nullptr;
            }

            if (char* const lilvparsed = _lilv_file_abspath(lilv_plugin_get_bundle_uri(plugin)))
            {
                bundlepath = _realpath_with_terminator(lilvparsed);
                std::free(lilvparsed);
            }

            if (bundlepath.empty())
            {
                last_error = "Invalid Bundle path";
                return nullptr;
            }
        }
        else
        {
            last_error = "Invalid URI";
            return nullptr;
        }

        Lv2Plugin* const retplugin = new Lv2Plugin;

        retplugin->uri = uri;
        retplugin->bundlepath = bundlepath;

        const LilvNode* const urinode = lilv_plugin_get_uri(plugin);

        // ------------------------------------------------------------------------------------------------------------
        // version

        {
            int minor, micro, release;

            if (LilvNodes* const minorNodes = lilv_plugin_get_value(plugin, ns.lv2core_minorVersion))
            {
                minor = lilv_node_as_int(lilv_nodes_get_first(minorNodes));
                lilv_nodes_free(minorNodes);
            }
            else
            {
                minor = 0;
            }

            if (LilvNodes* const microNodes = lilv_plugin_get_value(plugin, ns.lv2core_microVersion))
            {
                micro = lilv_node_as_int(lilv_nodes_get_first(microNodes));
                lilv_nodes_free(microNodes);
            }
            else
            {
                micro = 0;
            }

            if (LilvNodes* const releaseNodes = lilv_plugin_get_value(plugin, ns.mod_releaseNumber))
            {
                release = lilv_node_as_int(lilv_nodes_get_first(releaseNodes));
                lilv_nodes_free(releaseNodes);
            }
            else
            {
                release = 0;
            }

            retplugin->version = format("%d.%d-%d", minor, micro, release);
        }

        // ------------------------------------------------------------------------------------------------------------
        // flags

        if (path_contains(bundlepath, homedir()))
            retplugin->flags |= Lv2PluginIsUserRemovable;

        if (lilv_world_ask(world, urinode, ns.dgcs_blockImage, nullptr))
            retplugin->flags |= Lv2PluginHasBlockImageStyling;

        if (lilv_world_ask(world, urinode, ns.dgcs_blockSettings, nullptr))
            retplugin->flags |= Lv2PluginHasBlockSettingsStyling;

        updatePluginLicenseFlags(uri, plugin, retplugin);

        // ------------------------------------------------------------------------------------------------------------
        // name

        if (LilvNode* const node = lilv_plugin_get_name(plugin))
        {
            retplugin->name = lilv_node_as_string(node);
            lilv_node_free(node);
        }

        // ------------------------------------------------------------------------------------------------------------
        // abbreviation

        if (LilvNodes* const nodes = lilv_plugin_get_value(plugin, ns.darkglass_abbreviation))
        {
            retplugin->abbreviation = lilv_node_as_string(lilv_nodes_get_first(nodes));
            lilv_nodes_free(nodes);
        }

        // ------------------------------------------------------------------------------------------------------------
        // category

        if (LilvNodes* const nodes = lilv_plugin_get_value(plugin, ns.rdf_type))
        {
            LILV_FOREACH(nodes, it, nodes)
            {
                const LilvNode* const node2 = lilv_nodes_get(nodes, it);
                const char* const nodestr = lilv_node_as_string(node2);

                if (nodestr == nullptr)
                    continue;

                // darkglass category, e.g. "a dg:FuzzBlock"
                if (const char* cat = std::strstr(nodestr, LV2_DARKGLASS_PROPERTIES_PREFIX))
                {
                    cat += 32; // strlen(LV2_DARKGLASS_PROPERTIES_PREFIX)

                    /**/ if (std::strcmp(nodestr, "AmpBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryAmp;
                    else if (std::strcmp(nodestr, "CabBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryCab;
                    else if (std::strcmp(nodestr, "DelayBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryDelay;
                    else if (std::strcmp(nodestr, "DistortionBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryDistortion;
                    else if (std::strcmp(nodestr, "DynamicBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryDynamic;
                    else if (std::strcmp(nodestr, "EQBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryEQ;
                    else if (std::strcmp(nodestr, "FilterBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryFilter;
                    else if (std::strcmp(nodestr, "FuzzBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryFuzz;
                    else if (std::strcmp(nodestr, "LoaderBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryLoader;
                    else if (std::strcmp(nodestr, "ModulationBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryModulation;
                    else if (std::strcmp(nodestr, "OverdriveBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryOverdrive;
                    else if (std::strcmp(nodestr, "PitchBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryPitch;
                    else if (std::strcmp(nodestr, "ReverbBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryReverb;
                    else if (std::strcmp(nodestr, "SynthBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategorySynth;
                    else if (std::strcmp(nodestr, "SystemBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategorySystem;
                    else if (std::strcmp(nodestr, "UtilityBlock") == 0)
                        retplugin->dgCategory = kDarkglassCategoryUtility;

                    if (retplugin->dgCategory != kDarkglassCategoryNone)
                        continue;
                }

                if (const char* cat = std::strstr(nodestr, LV2_CORE_PREFIX))
                {
                    cat += 29; // strlen(LV2_CORE_PREFIX)

                    /**/ if (std::strcmp(cat, "Plugin") == 0)
                        continue;
                    else if (std::strcmp(cat, "DelayPlugin") == 0)
                        retplugin->category = kLv2CategoryDelay;
                    else if (std::strcmp(cat, "DistortionPlugin") == 0)
                        retplugin->category = kLv2CategoryDistortion;
                    else if (std::strcmp(cat, "WaveshaperPlugin") == 0)
                        retplugin->category = kLv2CategoryDistortionWaveshaper;
                    else if (std::strcmp(cat, "DynamicsPlugin") == 0)
                        retplugin->category = kLv2CategoryDynamics;
                    else if (std::strcmp(cat, "AmplifierPlugin") == 0)
                        retplugin->category = kLv2CategoryDynamicsAmplifier;
                    else if (std::strcmp(cat, "CompressorPlugin") == 0)
                        retplugin->category = kLv2CategoryDynamicsCompressor;
                    else if (std::strcmp(cat, "EnvelopePlugin") == 0)
                        retplugin->category = kLv2CategoryDynamicsEnvelope;
                    else if (std::strcmp(cat, "ExpanderPlugin") == 0)
                        retplugin->category = kLv2CategoryDynamicsExpander;
                    else if (std::strcmp(cat, "GatePlugin") == 0)
                        retplugin->category = kLv2CategoryDynamicsGate;
                    else if (std::strcmp(cat, "LimiterPlugin") == 0)
                        retplugin->category = kLv2CategoryDynamicsLimiter;
                    else if (std::strcmp(cat, "FilterPlugin") == 0)
                        retplugin->category = kLv2CategoryFilter;
                    else if (std::strcmp(cat, "AllpassPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterAllpass;
                    else if (std::strcmp(cat, "BandpassPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterBandpass;
                    else if (std::strcmp(cat, "CombPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterComb;
                    else if (std::strcmp(cat, "EQPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterEqualiser;
                    else if (std::strcmp(cat, "MultiEQPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterEqualiserMultiband;
                    else if (std::strcmp(cat, "ParaEQPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterEqualiserParametric;
                    else if (std::strcmp(cat, "HighpassPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterHighpass;
                    else if (std::strcmp(cat, "LowpassPlugin") == 0)
                        retplugin->category = kLv2CategoryFilterLowpass;
                    else if (std::strcmp(cat, "GeneratorPlugin") == 0)
                        retplugin->category = kLv2CategoryGenerator;
                    else if (std::strcmp(cat, "ConstantPlugin") == 0)
                        retplugin->category = kLv2CategoryGeneratorConstant;
                    else if (std::strcmp(cat, "InstrumentPlugin") == 0)
                        retplugin->category = kLv2CategoryGeneratorInstrument;
                    else if (std::strcmp(cat, "OscillatorPlugin") == 0)
                        retplugin->category = kLv2CategoryGeneratorOscillator;
                    else if (std::strcmp(cat, "ModulatorPlugin") == 0)
                        retplugin->category = kLv2CategoryModulator;
                    else if (std::strcmp(cat, "ChorusPlugin") == 0)
                        retplugin->category = kLv2CategoryModulatorChorus;
                    else if (std::strcmp(cat, "FlangerPlugin") == 0)
                        retplugin->category = kLv2CategoryModulatorFlanger;
                    else if (std::strcmp(cat, "PhaserPlugin") == 0)
                        retplugin->category = kLv2CategoryModulatorPhaser;
                    else if (std::strcmp(cat, "ReverbPlugin") == 0)
                        retplugin->category = kLv2CategoryReverb;
                    else if (std::strcmp(cat, "SimulatorPlugin") == 0)
                        retplugin->category = kLv2CategorySimulator;
                    else if (std::strcmp(cat, "SpatialPlugin") == 0)
                        retplugin->category = kLv2CategorySpatial;
                    else if (std::strcmp(cat, "SpectralPlugin") == 0)
                        retplugin->category = kLv2CategorySpectral;
                    else if (std::strcmp(cat, "PitchPlugin") == 0)
                        retplugin->category = kLv2CategorySpectralPitchShifter;
                    else if (std::strcmp(cat, "UtilityPlugin") == 0)
                        retplugin->category = kLv2CategoryUtility;
                    else if (std::strcmp(cat, "AnalyserPlugin") == 0)
                        retplugin->category = kLv2CategoryUtilityAnalyser;
                    else if (std::strcmp(cat, "ConverterPlugin") == 0)
                        retplugin->category = kLv2CategoryUtilityConverter;
                    else if (std::strcmp(cat, "FunctionPlugin") == 0)
                        retplugin->category = kLv2CategoryUtilityFunction;
                    else if (std::strcmp(cat, "MixerPlugin") == 0)
                        retplugin->category = kLv2CategoryUtilityMixer;
                    else if (std::strcmp(cat, "MIDIPlugin") == 0)
                        retplugin->category = kLv2CategoryMIDI;
                }
            }

            lilv_nodes_free(nodes);
        }

        // apply darkglass category if not provided and we have a nice match from lv2 one
        if (retplugin->dgCategory == kDarkglassCategoryNone)
        {
            switch (retplugin->category)
            {
            case kLv2CategoryDelay:
                retplugin->dgCategory = kDarkglassCategoryDelay;
                break;
            case kLv2CategoryDynamics:
            case kLv2CategoryDynamicsCompressor:
            case kLv2CategoryDynamicsExpander:
            case kLv2CategoryDynamicsLimiter:
            case kLv2CategoryDynamicsGate:
                retplugin->dgCategory = kDarkglassCategoryDynamic;
                break;
            case kLv2CategoryDynamicsAmplifier:
                retplugin->dgCategory = kDarkglassCategoryAmp;
                break;
            case kLv2CategoryFilter:
            case kLv2CategoryFilterAllpass:
            case kLv2CategoryFilterBandpass:
            case kLv2CategoryFilterComb:
            case kLv2CategoryFilterHighpass:
            case kLv2CategoryFilterLowpass:
                retplugin->dgCategory = kDarkglassCategoryFilter;
                break;
            case kLv2CategoryFilterEqualiser:
            case kLv2CategoryFilterEqualiserMultiband:
            case kLv2CategoryFilterEqualiserParametric:
                retplugin->dgCategory = kDarkglassCategoryEQ;
                break;
            case kLv2CategoryModulator:
            case kLv2CategoryModulatorChorus:
            case kLv2CategoryModulatorFlanger:
            case kLv2CategoryModulatorPhaser:
                retplugin->dgCategory = kDarkglassCategoryModulation;
                break;
            case kLv2CategoryReverb:
                retplugin->dgCategory = kDarkglassCategoryReverb;
                break;
            case kLv2CategorySpectralPitchShifter:
                retplugin->dgCategory = kDarkglassCategoryPitch;
                break;
            case kLv2CategoryUtility:
            case kLv2CategoryUtilityAnalyser:
            case kLv2CategoryUtilityMixer:
                retplugin->dgCategory = kDarkglassCategoryUtility;
                break;
            case kLv2CategoryNone:
            case kLv2CategoryDistortion: // too generic
            case kLv2CategoryDistortionWaveshaper:
            case kLv2CategoryDynamicsEnvelope:
            case kLv2CategoryGenerator:
            case kLv2CategoryGeneratorConstant:
            case kLv2CategoryGeneratorOscillator:
            case kLv2CategoryGeneratorInstrument:
            case kLv2CategoryMIDI:
            case kLv2CategorySpatial:
            case kLv2CategorySpectral:
            case kLv2CategorySimulator:
            case kLv2CategoryUtilityConverter:
            case kLv2CategoryUtilityFunction:
            case kLv2CategoryCount:
                break;
            }
        }

        // ------------------------------------------------------------------------------------------------------------
        // darkglass instrument, e.g. "dg:betterSuitedFor dg:bass"

        if (LilvNodes* const nodes = lilv_plugin_get_value(plugin, ns.darkglass_betterSuitedFor))
        {
            const char* const instrument = lilv_node_as_string(lilv_nodes_get_first(nodes));

            /**/ if (std::strcmp(instrument, LV2_DARKGLASS_PROPERTIES__bass) == 0)
                retplugin->betterSuitedFor = kInstrumentBass;
            else if (std::strcmp(instrument, LV2_DARKGLASS_PROPERTIES__guitar) == 0)
                retplugin->betterSuitedFor = kInstrumentGuitar;

            lilv_nodes_free(nodes);
        }

        // ------------------------------------------------------------------------------------------------------------
        // ports

        if (const uint32_t numports = lilv_plugin_get_num_ports(plugin))
        {
            bool supported = true;

            for (uint32_t i = 0; i < numports; ++i)
            {
                const LilvPort* const port = lilv_plugin_get_port_by_index(plugin, i);

                bool hasDirection = false;
                bool isGood = false;

                if (LilvNodes* const typenodes = lilv_port_get_value(plugin, port, ns.rdf_type))
                {
                    LILV_FOREACH(nodes, it, typenodes)
                    {
                        const char* const typestr = lilv_node_as_string(lilv_nodes_get(typenodes, it));

                        if (typestr == nullptr)
                            continue;

                        // ignore raw port type
                        if (std::strcmp(typestr, LV2_CORE__Port) == 0)
                            continue;

                        // direction (input or output) is required
                        if (std::strcmp(typestr, LV2_CORE__InputPort) == 0) {
                            hasDirection = true;
                            continue;
                        }
                        if (std::strcmp(typestr, LV2_CORE__OutputPort) == 0) {
                            hasDirection = true;
                            continue;
                        }

                        // ignore morph ports if base type is supported
                        if (std::strcmp(typestr, LV2_MORPH__MorphPort) == 0)
                            continue;

                        // check base type, must be supported
                        if (std::strcmp(typestr, LV2_ATOM__AtomPort) == 0) {
                            isGood = true;
                            continue;
                        }
                        if (std::strcmp(typestr, LV2_CORE__AudioPort) == 0) {
                            isGood = true;
                            continue;
                        }
                        if (std::strcmp(typestr, LV2_CORE__ControlPort) == 0) {
                            isGood = true;
                            continue;
                        }
                        if (std::strcmp(typestr, LV2_CORE__CVPort) == 0) {
                            isGood = true;
                            continue;
                        }
                        if (std::strcmp(typestr, LV2_MOD__CVPort) == 0) {
                            isGood = true;
                            continue;
                        }
                    }
                    lilv_nodes_free(typenodes);
                }

                if (! (hasDirection && isGood))
                {
                    supported = false;
                    break;
                }
            }

            if (! supported)
            {
                last_error = "Plugin uses non-supported port types";
                return nullptr;
            }

            retplugin->ports.resize(numports);

            for (uint32_t i = 0; i < numports; ++i)
            {
                const LilvPort* const port = lilv_plugin_get_port_by_index(plugin, i);
                Lv2Port& retport(retplugin->ports[i]);

                if (LilvNodes* const nodes = lilv_port_get_value(plugin, port, ns.rdf_type))
                {
                    LILV_FOREACH(nodes, it, nodes)
                    {
                        const LilvNode* const node2 = lilv_nodes_get(nodes, it);
                        const char* const nodestr = lilv_node_as_string(node2);

                        /**/ if (std::strcmp(nodestr, LV2_CORE__OutputPort) == 0)
                            retport.flags |= Lv2PortIsOutput;
                        else if (std::strcmp(nodestr, LV2_CORE__AudioPort) == 0)
                            retport.flags |= Lv2PortIsAudio;
                        else if (std::strcmp(nodestr, LV2_CORE__ControlPort) == 0)
                            retport.flags |= Lv2PortIsControl;
                    }
                    lilv_nodes_free(nodes);
                }

                if (const LilvNode* const symbolnode = lilv_port_get_symbol(plugin, port))
                    retport.symbol = lilv_node_as_string(symbolnode);

                if (LilvNode* const node = lilv_port_get_name(plugin, port))
                {
                    retport.name = lilv_node_as_string(node);
                    lilv_node_free(node);
                }

                if (LilvNodes* const nodes = lilv_port_get_value(plugin, port, ns.lv2core_shortName))
                {
                    retport.shortname = lilv_node_as_string(lilv_nodes_get_first(nodes));
                    lilv_nodes_free(nodes);
                }

                /**/ if ((retport.flags & Lv2PortIsAudio) != 0)
                {
                    if (LilvNodes* const nodes = lilv_port_get_value(plugin, port, ns.lv2core_portProperty))
                    {
                        LILV_FOREACH(nodes, itprop, nodes)
                        {
                            const char* const propuri = lilv_node_as_string(lilv_nodes_get(nodes, itprop));

                            if (std::strcmp(propuri, LV2_CORE__isSideChain) == 0)
                                retport.flags |= Lv2PortIsSidechain;
                        }

                        lilv_nodes_free(nodes);
                    }
                }
                else if ((retport.flags & Lv2PortIsControl) != 0)
                {
                    if (LilvNodes* const nodes = lilv_port_get_value(plugin, port, ns.lv2core_portProperty))
                    {
                        LILV_FOREACH(nodes, itprop, nodes)
                        {
                            const char* const propuri = lilv_node_as_string(lilv_nodes_get(nodes, itprop));

                            /**/ if (std::strcmp(propuri, LV2_CORE__toggled) == 0)
                                retport.flags |= Lv2ParameterToggled;
                            else if (std::strcmp(propuri, LV2_CORE__integer) == 0)
                                retport.flags |= Lv2ParameterInteger;
                            else if (std::strcmp(propuri, LV2_CORE__enumeration) == 0)
                                retport.flags |= Lv2ParameterEnumerated;
                            else if (std::strcmp(propuri, LV2_PORT_PROPS__expensive) == 0)
                                retport.flags |= Lv2ParameterExpensive;
                            else if (std::strcmp(propuri, LV2_PORT_PROPS__logarithmic) == 0)
                                retport.flags |= Lv2ParameterLogarithmic;
                            else if (std::strcmp(propuri, LV2_PORT_PROPS__notOnGUI) == 0)
                                retport.flags |= Lv2ParameterHidden;
                            else if (std::strcmp(propuri, LV2_DARKGLASS_PROPERTIES__mayUpdateBlockedState) == 0)
                                retport.flags |= Lv2ParameterMayUpdateBlockedState;
                            else if (std::strcmp(propuri, LV2_DARKGLASS_PROPERTIES__savedToPreset) == 0)
                                retport.flags |= Lv2ParameterSavedToPreset;
                            else if (std::strcmp(propuri, LV2_DARKGLASS_PROPERTIES__expressionPedalControl) == 0)
                                retport.flags |= Lv2ParameterExpressionPedalControl;
                        }

                        lilv_nodes_free(nodes);
                    }

                    if (LilvNodes* const xdesignation = lilv_port_get_value(plugin, port, ns.lv2core_designation))
                    {
                        const char* const designation = lilv_node_as_string(lilv_nodes_get_first(xdesignation));

                        if (std::strcmp(designation, LV2_CORE__enabled) == 0)
                            retport.designation = kLv2DesignationEnabled;
                        else if (std::strcmp(designation, LV2_TIME__beatsPerMinute) == 0)
                            retport.designation = kLv2DesignationBPM;
                        else if (std::strcmp(designation, LV2_DARKGLASS_PROPERTIES__quickPot) == 0)
                            retport.designation = kLv2DesignationQuickPot;
                        else if (std::strcmp(designation, LV2_KXSTUDIO_PROPERTIES__Reset) == 0)
                            retport.designation = kLv2DesignationReset;

                        lilv_nodes_free(xdesignation);
                    }

                    LilvNodes* const xminimum = lilv_port_get_value(plugin, port, ns.lv2core_minimum);
                    LilvNodes* const xmaximum = lilv_port_get_value(plugin, port, ns.lv2core_maximum);
                    LilvNodes* const xdefault = lilv_port_get_value(plugin, port, ns.lv2core_default);

                    if (xminimum != nullptr && xmaximum != nullptr)
                    {
                        retport.min = lilv_node_as_float(lilv_nodes_get_first(xminimum));
                        retport.max = lilv_node_as_float(lilv_nodes_get_first(xmaximum));

                        if (retport.min >= retport.max)
                            retport.max = retport.min + 1.f;

                        if (xdefault != nullptr)
                        {
                            retport.def = lilv_node_as_float(lilv_nodes_get_first(xdefault));

                            if (retport.def < retport.min)
                                retport.def = retport.min;
                            else if (retport.def > retport.max)
                                retport.def = retport.max;
                        }
                        else
                        {
                            retport.def = retport.min;
                        }
                    }

                    lilv_nodes_free(xminimum);
                    lilv_nodes_free(xmaximum);
                    lilv_nodes_free(xdefault);

                    if (LilvScalePoints* const scalepoints = lilv_port_get_scale_points(plugin, port))
                    {
                        if (const unsigned int scalepointcount = lilv_scale_points_size(scalepoints))
                        {
                            // get all scalepoints and sort them by value
                            std::map<double, Lv2ScalePoint> sortedpoints;

                            LILV_FOREACH(scale_points, itscl, scalepoints)
                            {
                                const LilvScalePoint* const scalepoint = lilv_scale_points_get(scalepoints, itscl);
                                const LilvNode* const xlabel = lilv_scale_point_get_label(scalepoint);
                                const LilvNode* const xvalue = lilv_scale_point_get_value(scalepoint);

                                if (xlabel == nullptr || xvalue == nullptr)
                                    continue;

                                const double valueid = lilv_node_as_float(xvalue);
                                sortedpoints[valueid] = {
                                    .label = lilv_node_as_string(xlabel),
                                    .value = lilv_node_as_float(xvalue),
                                };
                            }

                            // now store them sorted
                            for (auto& scalepoint : sortedpoints)
                                retport.scalePoints.emplace_back(scalepoint.second);
                        }

                        lilv_scale_points_free(scalepoints);
                    }

                    if (LilvNodes* const uunits = lilv_port_get_value(plugin, port, ns.units_unit))
                    {
                        const char* uuri = lilv_node_as_uri(lilv_nodes_get_first(uunits));

                        // using pre-existing lv2 unit
                        if (uuri != nullptr)
                        {
                            if (std::strncmp(uuri, LV2_UNITS_PREFIX, std::strlen(LV2_UNITS_PREFIX)) == 0)
                            {
                                uuri += std::strlen(LV2_UNITS_PREFIX);

                                /**/ if (std::strcmp(uuri, "s") == 0)
                                    retport.unit = "s";
                                else if (std::strcmp(uuri, "ms") == 0)
                                    retport.unit = "ms";
                                else if (std::strcmp(uuri, "db") == 0)
                                    retport.unit = "dB";
                                else if (std::strcmp(uuri, "pc") == 0)
                                    retport.unit = "%";
                                else if (std::strcmp(uuri, "hz") == 0)
                                    retport.unit = "Hz";
                                else if (std::strcmp(uuri, "khz") == 0)
                                    retport.unit = "kHz";
                                else if (std::strcmp(uuri, "mhz") == 0)
                                    retport.unit = "MHz";
                                else if (std::strcmp(uuri, "cent") == 0)
                                    retport.unit = "ct";
                                else if (std::strcmp(uuri, "semitone12TET") == 0)
                                    retport.unit = "semi";
                            }
                            else if (std::strcmp(uuri, LV2_DARKGLASS_PROPERTIES__oneDecimalPoint) == 0)
                            {
                                retport.unit = "1dPt";
                            }
                        }

                        lilv_nodes_free(uunits);
                    }
                }
            }
        }

        // ------------------------------------------------------------------------------------------------------------
        // properties

        {
            std::map<std::string, Lv2Property> properties;

            const auto get_properties = [=, &properties](const bool writable)
            {
                if (LilvNodes* const patches = lilv_plugin_get_value(plugin, writable ? ns.patch_writable
                                                                                        : ns.patch_readable))
                {
                    Lv2Property property;

                    // used to fetch default path value
                    LilvNode* const statenode = lilv_world_get(world, urinode, ns.state_state, nullptr);

                    LILV_FOREACH(nodes, itpatches, patches)
                    {
                        const LilvNode* const patch = lilv_nodes_get(patches, itpatches);

                        property = {};
                        property.uri = lilv_node_as_uri(patch);

                        if (properties.find(property.uri) != properties.end())
                            continue;

                        // type must be lv2:Parameter
                        if (LilvNode* const typeNode = lilv_world_get(world, patch, ns.rdf_type, nullptr))
                        {
                            if (std::strcmp(lilv_node_as_uri(typeNode), LV2_CORE__Parameter) != 0)
                            {
                                lilv_node_free(typeNode);
                                continue;
                            }
                            lilv_node_free(typeNode);
                        }
                        else
                        {
                            continue;
                        }

                        // must contain label
                        if (LilvNode* const labelNode = lilv_world_get(world, patch, ns.rdfs_label, nullptr))
                        {
                            property.name = lilv_node_as_string(labelNode);
                            lilv_node_free(labelNode);
                        }

                        if (property.name.empty())
                            continue;

                        // must contain range and be atom type
                        if (LilvNode* const rangeNode = lilv_world_get(world, patch, ns.rdfs_range, nullptr))
                        {
                            const char* range = lilv_node_as_string(rangeNode);
                            if (std::strncmp(range, LV2_ATOM_PREFIX, std::strlen(LV2_ATOM_PREFIX)) == 0)
                            {
                                range += std::strlen(LV2_ATOM_PREFIX);

                                /**/ if (std::strcmp(range, "Bool") == 0)
                                    property.flags = Lv2PropertyIsParameter|Lv2ParameterInteger|Lv2ParameterToggled;
                                else if (std::strcmp(range, "Int") == 0)
                                    property.flags = Lv2PropertyIsParameter|Lv2ParameterInteger;
                                else if (std::strcmp(range, "Float") == 0)
                                    property.flags = Lv2PropertyIsParameter;
                                else if (std::strcmp(range, "Path") == 0)
                                    property.flags = Lv2PropertyIsPath;
                            }

                            lilv_node_free(rangeNode);
                        }

                        if (property.flags == 0)
                            continue;

                        // set default value
                        if (property.flags == Lv2PropertyIsPath)
                        {
                            if (LilvNode* const keynode = lilv_new_uri(world, property.uri.c_str()))
                            {
                                if (LilvNode* const valuenode = lilv_world_get(world, statenode, keynode, nullptr))
                                {
                                    if (char* const path = _lilv_file_abspath(valuenode))
                                    {
                                        property.defpath = path;
                                        std::free(path);
                                    }

                                    lilv_node_free(valuenode);
                                }

                                lilv_node_free(keynode);
                            }
                        }
                        else
                        {
                            LilvNode* const xminimum = lilv_world_get(world, patch, ns.lv2core_minimum, nullptr);
                            LilvNode* const xmaximum = lilv_world_get(world, patch, ns.lv2core_maximum, nullptr);
                            LilvNode* const xdefault = lilv_world_get(world, patch, ns.lv2core_default, nullptr);

                            if (xminimum != nullptr && xmaximum != nullptr)
                            {
                                property.min = lilv_node_as_float(xminimum);
                                property.max = lilv_node_as_float(xmaximum);
                            }
                            else
                            {
                                property.min = 0.f;
                                property.max = 1.f;
                            }

                            if (xdefault != nullptr)
                                property.def = std::min(property.max,
                                                        std::max(property.min,
                                                                    lilv_node_as_float(xdefault)));
                            else
                                property.def = property.min;

                            lilv_node_free(xminimum);
                            lilv_node_free(xmaximum);
                            lilv_node_free(xdefault);
                        }

                        // set shortname (optional)
                        if (LilvNode* const node = lilv_world_get(world, patch, ns.lv2core_shortName, nullptr))
                        {
                            property.shortname = lilv_node_as_string(node);
                            lilv_node_free(node);
                        }

                        if (! writable)
                            property.flags |= Lv2PropertyIsReadOnly;
                    }

                    properties[property.uri] = property;

                    lilv_node_free(statenode);
                    lilv_nodes_free(patches);
                }
            };

            get_properties(true);
            get_properties(false);

            if (const size_t count = properties.size())
            {
                retplugin->properties.reserve(count);

                for (auto& prop : properties)
                    retplugin->properties.emplace_back(prop.second);
            }
        }

        // ------------------------------------------------------------------------------------------------------------
        // presets

        if (LilvNodes* const presetnodes = lilv_plugin_get_related(plugin, ns.pset_Preset))
        {
            std::vector<const LilvNode*> loadedPresetResourceNodes;
            LV2_URID_Map uridMap = { this, _mapfn };

            // put data into an std::map first, so it's automatically ordered by key (URI)
            std::map<std::string, Lv2Preset> presets;

            LILV_FOREACH(nodes, it, presetnodes)
            {
                const LilvNode* const presetnode = lilv_nodes_get(presetnodes, it);

                // always load preset resource, required for preset data; if it fails, skip this preset
                if (lilv_world_load_resource(world, presetnode) == -1)
                    continue;

                LilvNode* const pcomment = lilv_world_get(world, presetnode, ns.rdfs_comment, nullptr);
                LilvNode* const plabel = lilv_world_get(world, presetnode, ns.rdfs_label, nullptr);

                // need to unload later
                loadedPresetResourceNodes.push_back(presetnode);

                if (plabel != nullptr)
                {
                    const std::string preseturi = lilv_node_as_uri(presetnode);

                    presets[preseturi] = {
                        .uri = preseturi,
                        .name = lilv_node_as_string(plabel),
                        .comment = pcomment != nullptr ? lilv_node_as_string(pcomment) : "",
                        .ports = {},
                    };

                    // load preset values
                    if (LilvState* const state = lilv_state_new_from_world(world, &uridMap, presetnode))
                    {
                        lilv_state_emit_port_values(state, _portfn, &presets[preseturi].ports);
                        lilv_state_free(state);
                    }
                    else
                    {
                        fprintf(stderr, "failed to load preset data for %s\n", preseturi.c_str());
                    }

                    lilv_node_free(plabel);
                }

                if (pcomment != nullptr)
                    lilv_node_free(pcomment);
            }

            for (const LilvNode* presetnode : loadedPresetResourceNodes)
                lilv_world_unload_resource(world, presetnode);

            lilv_nodes_free(presetnodes);

            // convert the map into a vector
            retplugin->presets.reserve(presets.size());

            for (const auto &map : presets)
                retplugin->presets.emplace_back(std::move(map.second));
        }

        // ------------------------------------------------------------------------------------------------------------
        // block images

        {
            const auto assignResourcePath = [&](std::string& resourcePathRef,
                                                const LilvNode* const resource)
            {
                if (LilvNodes* const nodes = lilv_plugin_get_value(plugin, resource))
                {
                    const LilvNode* const node = lilv_nodes_get_first(nodes);
                    if (lilv_node_is_uri(node))
                    {
                        if (char* const path = _lilv_file_abspath(node))
                        {
                            if (_is_valid_resource_path(path, bundlepath))
                                resourcePathRef = path;
                            std::free(path);
                        }
                    }
                    lilv_nodes_free(nodes);
                }
            };

            assignResourcePath(retplugin->blockImageOff, ns.darkglass_blockImageOff);
            assignResourcePath(retplugin->blockImageOn, ns.darkglass_blockImageOn);
        }

        // ------------------------------------------------------------------------------------------------------------

        PluginCache& cache = pluginsCache[uri];

        cache.plugin = std::shared_ptr<const Lv2Plugin>(retplugin);
        return cache.plugin;
      #else
        return {};
      #endif
    }

    std::shared_ptr<const CustomStyling::BlockImage> getPluginBlockImageStyling(const char* const uri)
    {
        assert(uri != nullptr);
        assert(*uri != '\0');

        PluginCache& cache = pluginsCache[uri];

        if (cache.plugin == nullptr)
            getPluginByURI(uri);

        std::shared_ptr<const Lv2Plugin> retplugin = cache.plugin;
        assert_return(retplugin != nullptr, nullptr);
        assert_return(retplugin->flags & Lv2PluginHasBlockImageStyling, nullptr);

      #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
        if (cache.blockImageStyling != nullptr)
            return cache.blockImageStyling;

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        LilvNode* stylingNode = nullptr;
        {
            LilvNode* const urinode = lilv_new_uri(world, uri);

            if (urinode == nullptr)
            {
                last_error = "Invalid URI";
                return nullptr;
            }

            const LilvPlugin* const plugin = lilv_plugins_get_by_uri(plugins, urinode);

            lilv_node_free(urinode);

            if (plugin == nullptr)
            {
                last_error = "Invalid Plugin";
                return nullptr;
            }

            LilvNodes* const stylingNodes = lilv_plugin_get_value(plugin, ns.dgcs_blockImage);
            if (stylingNodes == nullptr)
            {
                last_error = "Plugin does not contain block styling";
                return nullptr;
            }

            stylingNode = lilv_node_duplicate(lilv_nodes_get_first(stylingNodes));

            lilv_nodes_free(stylingNodes);
        }

        CustomStyling::BlockImage* const styling = new CustomStyling::BlockImage;

        const auto assignParameterFromNode = [&](CustomStyling::BlockImage::Parameter& paramRef,
                                                 const LilvNode* const node)
        {
            if (LilvNode* const pathNode = lilv_world_get(world, node, ns.dgcs_path, nullptr))
            {
                if (char* const path = _lilv_file_abspath(pathNode))
                {
                    if (_is_valid_resource_path(path, retplugin->bundlepath))
                        paramRef.path = path;

                    std::free(path);
                }

                lilv_node_free(pathNode);
            }

            if (LilvNode* const xNode = lilv_world_get(world, node, ns.dgcs_x, nullptr))
            {
                if (lilv_node_is_int(xNode))
                    paramRef.x = std::max(0, lilv_node_as_int(xNode));

                lilv_node_free(xNode);
            }

            if (LilvNode* const yNode = lilv_world_get(world, node, ns.dgcs_y, nullptr))
            {
                if (lilv_node_is_int(yNode))
                    paramRef.y = std::max(0, lilv_node_as_int(yNode));

                lilv_node_free(yNode);
            }

            if (LilvNode* const widthNode = lilv_world_get(world, node, ns.dgcs_width, nullptr))
            {
                if (lilv_node_is_int(widthNode))
                    paramRef.width = std::max(0, lilv_node_as_int(widthNode));

                lilv_node_free(widthNode);
            }

            if (LilvNode* const heightNode = lilv_world_get(world, node, ns.dgcs_height, nullptr))
            {
                if (lilv_node_is_int(heightNode))
                    paramRef.height = std::max(0, lilv_node_as_int(heightNode));

                lilv_node_free(heightNode);
            }
        };
        const auto assignParameter = [&](CustomStyling::BlockImage::Parameter& paramRef,
                                         const LilvNode* const subject,
                                         const LilvNode* const predicate)
        {
            if (LilvNode* const node = lilv_world_get(world, subject, predicate, nullptr))
            {
                assignParameterFromNode(paramRef, node);
                lilv_node_free(node);
            }
        };

        if (LilvNode* const pathNode = lilv_world_get(world, stylingNode, ns.dgcs_path, nullptr))
        {
            if (char* const path = _lilv_file_abspath(pathNode))
            {
                if (_is_valid_resource_path(path, retplugin->bundlepath))
                    styling->path = path;

                std::free(path);
            }

            lilv_node_free(pathNode);
        }

        assignParameter(styling->bypass, stylingNode, ns.dgcs_bypass);

        if (LilvNodes* const parametersNodes = lilv_world_find_nodes(world, stylingNode, ns.dgcs_parameters, nullptr))
        {
            LILV_FOREACH(nodes, iter, parametersNodes)
            {
                const LilvNode* const parameterNode = lilv_nodes_get(parametersNodes, iter);

                LilvNode* const symbolNode = lilv_world_get(world, parameterNode, ns.lv2core_symbol, nullptr);
                if (symbolNode == nullptr)
                    continue;

                if (lilv_node_is_string(symbolNode))
                {
                    const char* const symbol = lilv_node_as_string(symbolNode);

                    assignParameterFromNode(styling->parameters[symbol], parameterNode);
                }

                lilv_node_free(symbolNode);
            }

            lilv_nodes_free(parametersNodes);
        }

        lilv_node_free(stylingNode);

        cache.blockImageStyling = std::shared_ptr<const CustomStyling::BlockImage>(styling);
      #endif
        return cache.blockImageStyling;
    }

    std::shared_ptr<const CustomStyling::BlockSettings> getPluginBlockSettingsStyling(const char* const uri)
    {
        assert(uri != nullptr);
        assert(*uri != '\0');

        PluginCache& cache = pluginsCache[uri];

        std::shared_ptr<const Lv2Plugin> retplugin = cache.plugin;
        assert_return(retplugin != nullptr, nullptr);
        assert_return(retplugin->flags & Lv2PluginHasBlockSettingsStyling, nullptr);

      #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
        if (cache.blockSettingsStyling != nullptr)
            return cache.blockSettingsStyling;

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        LilvNode* stylingNode = nullptr;
        {
            LilvNode* const urinode = lilv_new_uri(world, uri);

            if (urinode == nullptr)
            {
                last_error = "Invalid URI";
                return nullptr;
            }

            const LilvPlugin* const plugin = lilv_plugins_get_by_uri(plugins, urinode);

            lilv_node_free(urinode);

            if (plugin == nullptr)
            {
                last_error = "Invalid Plugin";
                return nullptr;
            }

            LilvNodes* const stylingNodes = lilv_plugin_get_value(plugin, ns.dgcs_blockSettings);
            if (stylingNodes == nullptr)
            {
                last_error = "Plugin does not contain block settings styling";
                return nullptr;
            }

            stylingNode = lilv_node_duplicate(lilv_nodes_get_first(stylingNodes));

            lilv_nodes_free(stylingNodes);
        }

        const auto assignFont = [&](CustomStyling::Font& fontRef, const LilvNode* const subject)
        {
            _assignFont(fontRef, retplugin->bundlepath, subject);
        };
        const auto assignImage = [&](CustomStyling::Image& imageRef,
                                     const LilvNode* const subject,
                                     const LilvNode* const predicate,
                                     const CustomStyling::Alignment alignmentDefault = CustomStyling::kAlignCenter)
        {
            _assignImage(imageRef, retplugin->bundlepath, subject, predicate, alignmentDefault);
        };
        const auto assignBypassControlImage = [&](CustomStyling::BlockSettings::Bypass::ControlImage& imageRef,
                                                  const LilvNode* const subject,
                                                  const LilvNode* const predicate)
        {
            _assignImage(imageRef, retplugin->bundlepath, subject, predicate, CustomStyling::kAlignCenter);
        };
        const auto assignOverlay = [&](CustomStyling::Overlay& overlayRef,
                                       const LilvNode* const subject,
                                       const LilvNode* const predicate)
        {
            _assignImage(overlayRef, retplugin->bundlepath, subject, predicate, CustomStyling::kAlignNone);
        };
        const auto assignParameterFromNode = [&](CustomStyling::BlockSettings::ParameterWidget& paramRef,
                                                 const LilvNode* const node)
        {
            assignImage(paramRef.background, node, ns.dgcs_background);
            assignImage(paramRef.backgroundScenes, node, ns.dgcs_backgroundScenes);
            assignImage(paramRef.control, node, ns.dgcs_control);
            assignOverlay(paramRef.overlays.blocked, node, ns.dgcs_blocked);
            assignOverlay(paramRef.overlays.inactive, node, ns.dgcs_inactive);
            assignOverlay(paramRef.overlays.inUse, node, ns.dgcs_inUse);
            assignOverlay(paramRef.overlays.unavailable, node, ns.dgcs_unavailable);

            if (LilvNode* const styleNode = lilv_world_get(world, node, ns.dgcs_style, nullptr))
            {
                const char* styleURI = lilv_node_is_uri(styleNode)
                                     ? lilv_node_as_uri(styleNode)
                                     : nullptr;

                if (styleURI != nullptr && std::strstr(styleURI, LV2_DARKGLASS_CUSTOM_STYLING_PREFIX) != nullptr)
                {
                    styleURI += std::strlen(LV2_DARKGLASS_CUSTOM_STYLING_PREFIX);

                    /**/ if (std::strcmp(styleURI, "fader") == 0)
                        paramRef.style = CustomStyling::BlockSettings::ParameterWidget::kStyleFader;
                    else if (std::strcmp(styleURI, "listWith2Slots") == 0)
                        paramRef.style = CustomStyling::BlockSettings::ParameterWidget::kStyleListWith2Slots;
                    else if (std::strcmp(styleURI, "listWith3Slots") == 0)
                        paramRef.style = CustomStyling::BlockSettings::ParameterWidget::kStyleListWith3Slots;
                }
                lilv_node_free(styleNode);
            }
        };
        const auto assignParameter = [&](CustomStyling::BlockSettings::ParameterWidget& paramRef,
                                         const LilvNode* const subject,
                                         const LilvNode* const predicate)
        {
            if (LilvNode* const node = lilv_world_get(world, subject, predicate, nullptr))
            {
                assignParameterFromNode(paramRef, node);
                lilv_node_free(node);
            }
        };

        CustomStyling::BlockSettings* const styling = new CustomStyling::BlockSettings;

        assignImage(styling->about, stylingNode, ns.dgcs_about, CustomStyling::kAlignBottomRight);
        assignImage(styling->background, stylingNode, ns.dgcs_background, CustomStyling::kAlignBottomRight);

        assignImage(styling->paginationDots, stylingNode, ns.dgcs_paginationDots, CustomStyling::kAlignBottomMid);

        if (LilvNode* const topBarNode = lilv_world_get(world, stylingNode, ns.dgcs_topBar, nullptr))
        {
            assignImage(styling->topBar.background, topBarNode, ns.dgcs_background);

            if (LilvNode* const blockNameNode = lilv_world_get(world, topBarNode, ns.dgcs_topBarBlockName, nullptr))
            {
                assignImage(styling->topBar.blockName.background, blockNameNode, ns.dgcs_background, CustomStyling::kAlignTopLeft);
                assignFont(styling->topBar.blockName.font, blockNameNode);

                lilv_node_free(blockNameNode);
            }

            if (LilvNode* const buttonsNode = lilv_world_get(world, topBarNode, ns.dgcs_topBarButtons, nullptr))
            {
                const auto assignPath = [&](std::string& pathRef, const LilvNode* const predicate)
                {
                    LilvNode* const pathNode = lilv_world_get(world, buttonsNode, predicate, nullptr);
                    if (pathNode == nullptr)
                        return;

                    char* const path = _lilv_file_abspath(pathNode);
                    if (path != nullptr && _is_valid_resource_path(path, retplugin->bundlepath))
                    {
                        pathRef = path;
                    }

                    std::free(path);
                    lilv_node_free(pathNode);
                };

                assignPath(styling->topBar.buttons.back, ns.dgcs_buttonBack);
                assignPath(styling->topBar.buttons.close, ns.dgcs_buttonClose);
                assignPath(styling->topBar.buttons.more, ns.dgcs_buttonMore);
                assignPath(styling->topBar.buttons.remove, ns.dgcs_buttonRemove);
                assignPath(styling->topBar.buttons.swap, ns.dgcs_buttonSwap);

                lilv_node_free(buttonsNode);
            }

            assignImage(styling->topBar.paginationButton, topBarNode, ns.dgcs_paginationButton, CustomStyling::kAlignNone);
            assignImage(styling->topBar.templatesButton, topBarNode, ns.dgcs_templatesButton, CustomStyling::kAlignNone);

            if (LilvNode* const sceneControlNode = lilv_world_get(world, topBarNode, ns.dgcs_topBarSceneControl, nullptr))
            {
                assignImage(styling->topBar.sceneControl.withBackgroundAndFont.background, sceneControlNode, ns.dgcs_background);
                assignFont(styling->topBar.sceneControl.withBackgroundAndFont.font, sceneControlNode);

                assignImage(styling->topBar.sceneControl.withImages.activeScene, sceneControlNode, ns.dgcs_sceneControlActiveScene);
                assignImage(styling->topBar.sceneControl.withImages.allScenes, sceneControlNode, ns.dgcs_sceneControlAllScenes);

                lilv_node_free(sceneControlNode);
            }

            lilv_node_free(topBarNode);
        }

        if (LilvNode* const node = lilv_world_get(world, stylingNode, ns.dgcs_bypass, nullptr))
        {
            assignImage(styling->bypass.background, node, ns.dgcs_background);
            assignImage(styling->bypass.backgroundScenes, node, ns.dgcs_backgroundScenes);
            assignBypassControlImage(styling->bypass.control, node, ns.dgcs_control);
            assignOverlay(styling->bypass.overlays.inUse, node, ns.dgcs_inUse);
            lilv_node_free(node);
        }

        if (LilvNode* const paddingNode = lilv_world_get(world, stylingNode, ns.dgcs_parameterStartPadding, nullptr))
        {
            if (lilv_node_is_int(paddingNode))
                styling->parameterStartPadding = std::clamp(lilv_node_as_int(paddingNode), 0, CustomStyling::kMaxParameterStartPadding);

            lilv_node_free(paddingNode);
        }

        assignParameter(styling->defaultWidgets.knob, stylingNode, ns.dgcs_knob);
        assignParameter(styling->defaultWidgets.list, stylingNode, ns.dgcs_list);
        assignParameter(styling->defaultWidgets.meter, stylingNode, ns.dgcs_meter);
        assignParameter(styling->defaultWidgets.toggle, stylingNode, ns.dgcs_toggle);

        if (LilvNodes* const parametersNodes = lilv_world_find_nodes(world, stylingNode, ns.dgcs_parameters, nullptr))
        {
            LILV_FOREACH(nodes, iter, parametersNodes)
            {
                const LilvNode* const parameterNode = lilv_nodes_get(parametersNodes, iter);

                LilvNode* const symbolNode = lilv_world_get(world, parameterNode, ns.lv2core_symbol, nullptr);
                if (symbolNode == nullptr)
                    continue;

                if (lilv_node_is_string(symbolNode))
                {
                    const char* const symbol = lilv_node_as_string(symbolNode);

                    if (LilvNode* const indexNode = lilv_world_get(world, parameterNode, ns.lv2core_index, nullptr))
                    {
                        if (lilv_node_is_int(indexNode))
                        {
                            if (const int index = lilv_node_as_int(indexNode); index >= 0)
                                styling->parameterPositions[index] = symbol;
                        }

                        lilv_node_free(indexNode);
                    }

                    assignParameterFromNode(styling->parameters[symbol], parameterNode);
                }

                lilv_node_free(symbolNode);
            }

            lilv_nodes_free(parametersNodes);
        }

        lilv_node_free(stylingNode);

        cache.blockSettingsStyling = std::shared_ptr<const CustomStyling::BlockSettings>(styling);
      #endif
        return cache.blockSettingsStyling;
    }

   #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
    // helpers used for block and block settings
    void _assignFont(CustomStyling::Font& fontRef, const std::string& bundlepath, const LilvNode* const subject)
    {
        LilvNode* const fontNode = lilv_world_get(world, subject, ns.dgcs_font, nullptr);
        if (fontNode == nullptr)
            return;

        LilvNode* const fontPathNode = lilv_world_get(world, fontNode, ns.dgcs_path, nullptr);
        if (fontPathNode == nullptr)
        {
            lilv_node_free(fontNode);
            return;
        }

        char* const path = _lilv_file_abspath(fontPathNode);
        if (path == nullptr)
        {
            lilv_node_free(fontPathNode);
            lilv_node_free(fontNode);
            return;
        }

        if (_is_valid_resource_path(path, bundlepath))
        {
            if (LilvNode* const fontSizeNode = lilv_world_get(world, fontNode, ns.dgcs_size, nullptr))
            {
                if (lilv_node_is_int(fontSizeNode))
                {
                    fontRef.path = path;
                    fontRef.size = lilv_node_as_int(fontSizeNode);
                }
                lilv_node_free(fontSizeNode);
            }
        }

        std::free(path);
        lilv_node_free(fontPathNode);
        lilv_node_free(fontNode);
    }

    template<class ImageClass = CustomStyling::Image>
    void _assignImage(ImageClass& imageRef,
                      const std::string& bundlepath,
                      const LilvNode* const subject,
                      const LilvNode* const predicate,
                      const CustomStyling::Alignment alignmentDefault)
    {
        LilvNode* const imageNode = lilv_world_get(world, subject, predicate, nullptr);
        if (imageNode == nullptr)
            return;

        LilvNode* const imagePathNode = lilv_world_get(world, imageNode, ns.dgcs_path, nullptr);
        if (imagePathNode == nullptr)
        {
            lilv_node_free(imageNode);
            return;
        }

        char* const path = _lilv_file_abspath(imagePathNode);
        if (path == nullptr)
        {
            lilv_node_free(imagePathNode);
            lilv_node_free(imageNode);
            return;
        }

        if (_is_valid_resource_path(path, bundlepath))
        {
            imageRef.alignment = alignmentDefault;
            imageRef.path = path;

            if (LilvNode* const alignmentNode = lilv_world_get(world, imageNode, ns.dgcs_alignment, nullptr))
            {
                const char* alignmentURI = lilv_node_is_uri(alignmentNode)
                                         ? lilv_node_as_uri(alignmentNode)
                                         : nullptr;

                if (alignmentURI != nullptr && std::strstr(alignmentURI, LV2_DARKGLASS_CUSTOM_STYLING_PREFIX) != nullptr)
                {
                    alignmentURI += std::strlen(LV2_DARKGLASS_CUSTOM_STYLING_PREFIX);

                    /**/ if (std::strcmp(alignmentURI, "alignBottomLeft") == 0)
                        imageRef.alignment = CustomStyling::kAlignBottomLeft;
                    else if (std::strcmp(alignmentURI, "alignBottomMid") == 0)
                        imageRef.alignment = CustomStyling::kAlignBottomMid;
                    else if (std::strcmp(alignmentURI, "alignBottomRight") == 0)
                        imageRef.alignment = CustomStyling::kAlignBottomRight;
                    else if (std::strcmp(alignmentURI, "alignCenter") == 0)
                        imageRef.alignment = CustomStyling::kAlignCenter;
                    else if (std::strcmp(alignmentURI, "alignLeftMid") == 0)
                        imageRef.alignment = CustomStyling::kAlignLeftMid;
                    else if (std::strcmp(alignmentURI, "alignRightMid") == 0)
                        imageRef.alignment = CustomStyling::kAlignRightMid;
                    else if (std::strcmp(alignmentURI, "alignTopLeft") == 0)
                        imageRef.alignment = CustomStyling::kAlignTopLeft;
                    else if (std::strcmp(alignmentURI, "alignTopMid") == 0)
                        imageRef.alignment = CustomStyling::kAlignTopMid;
                    else if (std::strcmp(alignmentURI, "alignTopRight") == 0)
                        imageRef.alignment = CustomStyling::kAlignTopRight;
                }
                lilv_node_free(alignmentNode);
            }

            if (LilvNode* const offsetNode = lilv_world_get(world, imageNode, ns.dgcs_offsetX, nullptr))
            {
                if (lilv_node_is_int(offsetNode))
                    imageRef.offsetX = lilv_node_as_int(offsetNode);
                lilv_node_free(offsetNode);
            }

            if (LilvNode* const offsetNode = lilv_world_get(world, imageNode, ns.dgcs_offsetY, nullptr))
            {
                if (lilv_node_is_int(offsetNode))
                    imageRef.offsetY = lilv_node_as_int(offsetNode);
                lilv_node_free(offsetNode);
            }

            if constexpr (std::is_same_v<ImageClass, CustomStyling::BlockSettings::Bypass::ControlImage>)
            {
                if (LilvNode* const widthNode = lilv_world_get(world, imageNode, ns.dgcs_width, nullptr))
                {
                    if (lilv_node_is_int(widthNode))
                        imageRef.width = std::max(0, lilv_node_as_int(widthNode));

                    lilv_node_free(widthNode);
                }

                if (LilvNode* const heightNode = lilv_world_get(world, imageNode, ns.dgcs_height, nullptr))
                {
                    if (lilv_node_is_int(heightNode))
                        imageRef.height = std::max(0, lilv_node_as_int(heightNode));

                    lilv_node_free(heightNode);
                }
            }

            if constexpr (std::is_same_v<ImageClass, CustomStyling::Overlay>)
                _assignFont(imageRef.font, bundlepath, imageNode);
        }

        std::free(path);
        lilv_node_free(imagePathNode);
        lilv_node_free(imageNode);
    }
   #endif

    const Lv2Port& getPluginPort(const char* const uri, const char* const symbol)
    {
        assert(uri != nullptr && *uri != '\0');
        assert(symbol != nullptr && *symbol != '\0');

        if (std::shared_ptr<const Lv2Plugin> plugin = getPluginByURI(uri))
        {
            for (const Lv2Port& port : plugin->ports)
            {
                if (port.symbol == symbol)
                    return port;
            }
        }

        static const Lv2Port fallback;
        return fallback;
    }

    bool isPluginAvailable(const char* const uri) const
    {
        assert(uri != nullptr && *uri != '\0');

        return pluginsCache.find(uri) != pluginsCache.end();
    }

    void removePlugin(const char* const uri)
    {
        const std::vector<std::string>::const_iterator it = std::find(pluginURIs.cbegin(), pluginURIs.cend(), uri);
        assert_return(it != pluginURIs.cend(),);

        pluginURIs.erase(it);

        const std::unordered_map<std::string, PluginCache>::const_iterator it2 = pluginsCache.find(uri);
        assert_return(it2 != pluginsCache.cend(),);

        pluginsCache.erase(it2);
    }

   #ifdef MOD_CONNECTOR_SERIALIZED_LV2_DATA
    void addPluginFromSerializedData(const nlohmann::json& j)
    {
        const std::string uri = j["uri"].get<std::string>();

        if (pluginsCache.find(uri) == pluginsCache.end())
            pluginURIs.emplace_back(uri);

        PluginCache& cache = pluginsCache[uri] = {};

        Lv2Plugin* const plugin = new Lv2Plugin;

        plugin->uri = uri;
        plugin->bundlepath = j["bundlepath"].get<std::string>();
        plugin->version = j["version"].get<std::string>();
        plugin->flags = j["flags"].get<uint32_t>();
        plugin->name = j["name"].get<std::string>();
        plugin->category = static_cast<Lv2Category>(j["category"].get<int>());

        {
            const std::vector<nlohmann::json> jports = j["ports"].get<std::vector<nlohmann::json>>();
            plugin->ports.reserve(jports.size());

            for (const nlohmann::json& jport : jports)
            {
                std::vector<Lv2ScalePoint> scalePoints;
                if (jport.contains("scalePoints"))
                {
                    const std::vector<nlohmann::json> jscalePoints = jport["scalePoints"].get<std::vector<nlohmann::json>>();
                    scalePoints.reserve(jscalePoints.size());

                    for (const nlohmann::json& jscalePoint : jscalePoints)
                    {
                        Lv2ScalePoint scalePoint = {
                            .label = jscalePoint["label"].get<std::string>(),
                            .value = jscalePoint["value"].get<float>(),
                        };
                        scalePoints.emplace_back(std::move(scalePoint));
                    }
                }

                Lv2Port port = {
                    .symbol = jport["symbol"].get<std::string>(),
                    .name = jport["name"].get<std::string>(),
                    .shortname = jport["shortname"].get<std::string>(),
                    .flags = jport["flags"].get<uint32_t>(),
                    .designation = jport["designation"].get<uint32_t>(),
                    .def = jport["def"].get<float>(),
                    .min = jport["min"].get<float>(),
                    .max = jport["max"].get<float>(),
                    .unit = jport["unit"].get<std::string>(),
                    .scalePoints = std::move(scalePoints),
                };
                plugin->ports.emplace_back(std::move(port));
            }
        }

        {
            const std::vector<nlohmann::json> jproperties = j["properties"].get<std::vector<nlohmann::json>>();
            plugin->properties.reserve(jproperties.size());

            for (const nlohmann::json& jproperty : jproperties)
            {
                Lv2Property property = {
                    .uri = jproperty["uri"].get<std::string>(),
                    .name = jproperty["name"].get<std::string>(),
                    .shortname = jproperty["shortname"].get<std::string>(),
                    .flags = jproperty["flags"].get<uint32_t>(),
                    .defpath = jproperty["defpath"].get<std::string>(),
                    .def = jproperty["def"].get<float>(),
                    .min = jproperty["min"].get<float>(),
                    .max = jproperty["max"].get<float>(),
                };

                plugin->properties.emplace_back(std::move(property));
            }
        }

        // TODO presets

        plugin->blockImageOff = j["blockImageOff"].get<std::string>();
        plugin->blockImageOn = j["blockImageOn"].get<std::string>();

        cache.plugin.reset(plugin);
    }
   #else
    std::unordered_map<std::string, float> loadPluginState(const char* const path)
    {
        assert(path != nullptr && *path != '\0');

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        LV2_URID_Map uridMap = { this, _mapfn };
        LilvState* const state = lilv_state_new_from_file(world, &uridMap, nullptr, path);
        assert_return(state != nullptr, {});

        std::unordered_map<std::string, float> values;
        lilv_state_emit_port_values(state, _portfn, &values);
        lilv_state_free(state);

        return values;
    }

    bool bundleAdd(const char* const path, std::vector<std::string>* pluginsInBundlePtr = nullptr)
    {
        assert(path != nullptr && *path != '\0');
        assert(path[std::strlen(path) - 1] == PATH_SEP_CHAR);

        // stop now if bundle is already loaded
        if (std::find(bundles.begin(), bundles.end(), path) != bundles.end())
            return false;

        // query plugins in bundle
        std::vector<std::string> pluginsInBundleLocal;
        std::vector<std::string>& pluginsInBundle = pluginsInBundlePtr != nullptr
                                                  ? *pluginsInBundlePtr
                                                  : pluginsInBundleLocal;
        _pluginsInBundle(pluginsInBundle, path);
        assert_return(! pluginsInBundle.empty(), false);

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        // load the bundle
        if (LilvNode* const b = lilv_new_file_uri(world, nullptr, path))
        {
            lilv_world_load_bundle(world, b);
            lilv_node_free(b);
        }

        // add to loaded list
        bundles.emplace_back(path);

        // refresh cache
        plugins = lilv_world_get_all_plugins(world);
        pluginURIs.reserve(lilv_plugins_size(plugins));

        for (const std::string& uri : pluginsInBundle)
        {
            assert(pluginsCache.find(uri) == pluginsCache.end());

            pluginURIs.emplace_back(uri);
            pluginsCache[uri] = {};
        }

        return true;
    }

    bool bundleRemove(const char* const path, std::vector<std::string>* pluginsInBundlePtr = nullptr)
    {
        assert(path != nullptr && *path != '\0');
        assert(path[std::strlen(path) - 1] == PATH_SEP_CHAR);

        // stop now if bundle is not loaded
        if (std::find(bundles.begin(), bundles.end(), path) == bundles.end())
            return false;

        // query plugins in bundle
        std::vector<std::string> pluginsInBundleLocal;
        std::vector<std::string>& pluginsInBundle = pluginsInBundlePtr != nullptr
                                                  ? *pluginsInBundlePtr
                                                  : pluginsInBundleLocal;
        _pluginsInBundle(pluginsInBundle, path);
        assert_return(! pluginsInBundle.empty(), false);

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        // unload the bundle
        if (LilvNode* const b = lilv_new_file_uri(world, nullptr, path))
        {
            lilv_world_unload_bundle(world, b);
            lilv_node_free(b);
        }

        // remove from loaded list
        bundles.remove(path);

        // refresh cache
        plugins = lilv_world_get_all_plugins(world);

        for (const std::string& uri : pluginsInBundle)
           removePlugin(uri.c_str());

        return true;
    }

    void reloadLicenses()
    {
        const LilvPlugin* plugin;

       #ifdef MOD_CONNECTOR_LV2_BG_LOADING
        const pthread_mutex_guard pmg(bgLoadingMutex);
       #endif

        for (auto& it : pluginsCache)
        {
            const char* const uri = it.first.c_str();
            PluginCache& cache = it.second;

            if (cache.plugin == nullptr)
                continue;

            if (LilvNode* const urinode = lilv_new_uri(world, uri))
            {
                plugin = lilv_plugins_get_by_uri(plugins, urinode);
                lilv_node_free(urinode);
            }
            else
            {
                continue;
            }

            // NOTE the cached plugin is typically const, and we want it that way
            // reload of license information is the exception
            updatePluginLicenseFlags(uri, plugin, const_cast<Lv2Plugin*>(cache.plugin.get()));
        }
    }

    static bool getPluginsInBundle(const char* const path, std::vector<std::string>& pluginsInBundle)
    {
        assert(path != nullptr && *path != '\0');
        assert(path[std::strlen(path) - 1] == PATH_SEP_CHAR);

        _pluginsInBundle(pluginsInBundle, path);

        return ! pluginsInBundle.empty();
    }
   #endif

    void setupMonoStereoCombo(const char* const monoURI, const char* const stereoURI)
    {
        stereoToMonoPluginMapping[stereoURI] = monoURI;
    }

private:
    std::string& last_error;

   #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
    LilvWorld* const world = lilv_world_new();
    const LilvPlugins* plugins = nullptr;
    Lv2NamespaceDefinitions ns { world };
    std::list<std::string> bundles;
   #endif

    std::vector<std::string> pluginURIs;
    std::unordered_map<std::string, std::string> stereoToMonoPluginMapping;

    struct PluginCache {
        std::shared_ptr<const Lv2Plugin> plugin;
        std::shared_ptr<const CustomStyling::BlockImage> blockImageStyling;
        std::shared_ptr<const CustomStyling::BlockSettings> blockSettingsStyling;
    };
    std::unordered_map<std::string, PluginCache> pluginsCache;

   #ifdef MOD_CONNECTOR_LV2_BG_LOADING
    bool bgLoadingActive = true;
    pthread_t bgLoadingThread = {};
    pthread_mutex_t bgLoadingMutex;

    void bgLoadingRun()
    {
        while (bgLoadingActive)
        {
            msleep(MOD_CONNECTOR_LV2_BG_LOADING_IDLE_TIME);

            if (pthread_mutex_trylock(&bgLoadingMutex) != 0)
                continue;

            bool done = true;
            for (auto& it : pluginsCache)
            {
                const char* const uri = it.first.c_str();
                PluginCache& cache = it.second;

                if (const std::shared_ptr<const Lv2Plugin> plugin = cache.plugin)
                {
                    if ((plugin->flags & Lv2PluginHasBlockImageStyling) != 0 && cache.blockImageStyling == nullptr)
                    {
                        done = false;
                        getPluginBlockImageStyling(uri);
                        assert(cache.blockImageStyling != nullptr);
                        break;
                    }
                    if ((plugin->flags & Lv2PluginHasBlockSettingsStyling) != 0 && cache.blockSettingsStyling == nullptr)
                    {
                        done = false;
                        getPluginBlockSettingsStyling(uri);
                        assert(cache.blockSettingsStyling != nullptr);
                        break;
                    }
                    continue;
                }

                done = false;
                getPluginByURI(uri);
                assert(cache.plugin != nullptr);
                break;
            }

            pthread_mutex_unlock(&bgLoadingMutex);

            if (done)
                break;
        }
    }
   #endif

   #ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
    // NOTE Lv2PluginIsUserRemovable must have already been set, if relevant
    void updatePluginLicenseFlags(const char* licenseURI,
                                  const LilvPlugin* const lilvplugin,
                                  Lv2Plugin* const plugin) const
    {
        const bool dg_iface = lilv_plugin_has_extension_data(lilvplugin, ns.darkglass_license_interface);
        const bool mod_iface = lilv_plugin_has_extension_data(lilvplugin, ns.modlicense_interface);

        if (dg_iface || mod_iface)
        {
            plugin->flags |= Lv2PluginIsCommercial;

            static const std::string keysdir = _keysdir();

            std::string licensefile;
           #ifdef _DARKGLASS_DEVICE_PABLITO
            // system plugins in Anagram all share the same license URI
            // if bundle is not user removable, assume to be a system plugin
            if ((plugin->flags & Lv2PluginIsUserRemovable) == 0)
            {
               #ifdef _DARKGLASS_DEVICE_ANNIE
                licensefile = keysdir + "0e56981512d18d9fc0148f55291e8f9ae3cb76d6";
               #else
                licensefile = keysdir + "149e897c16e874bea75961557c8fef52567ad3db";
               #endif
            }
            else
           #endif
            {
                if (const auto it = stereoToMonoPluginMapping.find(licenseURI); it != stereoToMonoPluginMapping.cend())
                    licenseURI = it->second.c_str();

                licensefile = keysdir + _sha1(licenseURI);
            }

           #ifdef _DARKGLASS_DEVICE_PABLITO
            if (dg_iface)
            {
                if (LilvNodes* const uriNodes = lilv_plugin_get_value(lilvplugin, ns.darkglass_license_uri))
                {
                    LILV_FOREACH(nodes, it, uriNodes)
                    {
                        const LilvNode* const node = lilv_nodes_get(uriNodes, it);

                       #ifdef _DARKGLASS_DEVICE_ANNIE
                        static const char devuri[] = "urn:darkglass:annie";
                       #else
                        static const char devuri[] = "urn:darkglass:pablito";
                       #endif
                        if (lilv_node_is_uri(node) && std::strcmp(lilv_node_as_uri(node), devuri) == 0)
                        {
                            plugin->flags &= ~Lv2PluginIsCommercial;
                            break;
                        }
                    }
                    lilv_nodes_free(uriNodes);
                }
            }
           #endif

            if ((plugin->flags & Lv2PluginIsCommercial) != 0 && std::filesystem::exists(licensefile))
                plugin->flags |= Lv2PluginIsLicensed;
            else
                plugin->flags &= ~Lv2PluginIsLicensed;
        }
    }

    static LV2_URID _mapfn(LV2_URID_Map_Handle handle, const char* uri);
    static void _portfn(const char* symbol, void* userData, const void* value, uint32_t size, uint32_t type);
    static void _pluginsInBundle(std::vector<std::string>& pluginsInBundle, const char* bundlepath);
   #endif
};

// --------------------------------------------------------------------------------------------------------------------

Lv2World::Lv2World() : impl(new Impl(last_error)) {}
Lv2World::~Lv2World() { delete impl; }

// --------------------------------------------------------------------------------------------------------------------

#ifndef MOD_CONNECTOR_SERIALIZED_LV2_DATA
enum {
    k_urid_null,
    k_urid_atom_bool,
    k_urid_atom_int,
    k_urid_atom_long,
    k_urid_atom_float,
    k_urid_atom_double,
};

LV2_URID Lv2World::Impl::_mapfn(LV2_URID_Map_Handle, const char* const uri)
{
    assert_return(uri != nullptr && uri[0] != '\0', k_urid_null);

    static std::vector<std::string> mapping = {
        LV2_ATOM__Bool,
        LV2_ATOM__Int,
        LV2_ATOM__Long,
        LV2_ATOM__Float,
        LV2_ATOM__Double,
    };

    LV2_URID urid = 1;
    for (const std::string& uri2 : mapping)
    {
        if (uri2 == uri)
            return urid;
        ++urid;
    }

    mapping.emplace_back(uri);
    return urid;
}

void Lv2World::Impl::_portfn(const char* const symbol,
                             void* const userData,
                             const void* const value,
                             const uint32_t size,
                             const uint32_t type)
{
    std::unordered_map<std::string, float>& values = *static_cast<std::unordered_map<std::string, float>*>(userData);

    switch (type)
    {
    case k_urid_atom_bool:
    case k_urid_atom_int:
        if (size == sizeof(int32_t))
        {
            const int32_t svalue = *(const int32_t*)value;
            values[symbol] = static_cast<float>(svalue);
            return;
        }
        break;

    case k_urid_atom_long:
        if (size == sizeof(int64_t))
        {
            const int64_t svalue = *(const int64_t*)value;
            values[symbol] = static_cast<float>(svalue);
            return;
        }
        break;

    case k_urid_atom_float:
        if (size == sizeof(float))
        {
            const float svalue = *(const float*)value;
            values[symbol] = svalue;
            return;
        }
        break;

    case k_urid_atom_double:
        if (size == sizeof(double))
        {
            const double svalue = *(const double*)value;
            values[symbol] = static_cast<float>(svalue);
            return;
        }
        break;
    }

    mod_log_warn("Lv2World::_portfn(%s, %p, %p, %u, %u): called with unknown type\n",
                 symbol, userData, value, size, size);
}

void Lv2World::Impl::_pluginsInBundle(std::vector<std::string>& pluginsInBundle, const char* const bundlepath)
{
    if (LilvWorld* const w = lilv_world_new())
    {
       #ifdef LILV_OPTION_OBJECT_INDEX
        lilv_world_set_option(w, LILV_OPTION_OBJECT_INDEX, nullptr);
       #endif

        if (LilvNode* const b = lilv_new_file_uri(w, nullptr, bundlepath))
        {
            lilv_world_load_bundle(w, b);
            lilv_node_free(b);
        }

        const LilvPlugins* const wplugins = lilv_world_get_all_plugins(w);

        LILV_FOREACH(plugins, iter, wplugins)
        {
            const LilvPlugin* const p = lilv_plugins_get(wplugins, iter);

            pluginsInBundle.emplace_back(lilv_node_as_uri(lilv_plugin_get_uri(p)));
        }

        lilv_world_free(w);
    }
}
#endif

// --------------------------------------------------------------------------------------------------------------------

uint32_t Lv2World::getPluginCount() const noexcept
{
    return impl->getPluginCount();
}

const std::string& Lv2World::getPluginURI(const uint32_t index) const
{
    return impl->getPluginURI(index);
}

std::shared_ptr<const Lv2Plugin> Lv2World::getPluginByIndex(const uint32_t index) const
{
    return impl->getPluginByIndex(index);
}

std::shared_ptr<const Lv2Plugin> Lv2World::getPluginByURI(const char* const uri) const
{
    return impl->getPluginByURI(uri);
}

std::shared_ptr<const CustomStyling::BlockImage> Lv2World::getPluginBlockImageStyling(const char* uri) const
{
    return impl->getPluginBlockImageStyling(uri);
}

std::shared_ptr<const CustomStyling::BlockSettings> Lv2World::getPluginBlockSettingsStyling(const char* uri) const
{
    return impl->getPluginBlockSettingsStyling(uri);
}

const Lv2Port& Lv2World::getPluginPort(const char* const uri, const char* const symbol) const
{
    return impl->getPluginPort(uri, symbol);
}

bool Lv2World::isPluginAvailable(const char* const uri) const
{
    return impl->isPluginAvailable(uri);
}

#ifdef MOD_CONNECTOR_SERIALIZED_LV2_DATA
void Lv2World::addPluginFromSerializedData(const nlohmann::json& j)
{
    impl->addPluginFromSerializedData(j);
}

void Lv2World::removePlugin(const char* const uri)
{
    impl->removePlugin(uri);
}
#else
std::unordered_map<std::string, float> Lv2World::loadPluginState(const char* const path) const
{
    return impl->loadPluginState(path);
}

bool Lv2World::bundleAdd(const char* const path, std::vector<std::string>* pluginsInBundle)
{
    return impl->bundleAdd(path, pluginsInBundle);
}

bool Lv2World::bundleRemove(const char* const path, std::vector<std::string>* pluginsInBundle)
{
    return impl->bundleRemove(path, pluginsInBundle);
}

void Lv2World::reloadLicenses() const
{
    impl->reloadLicenses();
}

bool Lv2World::getPluginsInBundle(const char* const path, std::vector<std::string>& pluginsInBundle)
{
    return Impl::getPluginsInBundle(path, pluginsInBundle);
}
#endif

void Lv2World::setupMonoStereoCombo(const char* const monoURI, const char* const stereoURI) const
{
    impl->setupMonoStereoCombo(monoURI, stereoURI);
}

// --------------------------------------------------------------------------------------------------------------------
