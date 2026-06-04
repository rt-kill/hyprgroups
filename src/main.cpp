#include "bar.hpp"
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/Window.hpp>
#include <hyprland/src/desktop/Workspace.hpp>
#include <hyprland/src/layout/space/Space.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/KeybindManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/decorations/CHyprGroupBarDecoration.hpp>
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>

#include <algorithm>
#include <dlfcn.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static HANDLE              PHANDLE               = nullptr;
static CFunctionHook*      g_applyDecoHook       = nullptr;
static CHyprSignalListener configListener;
static CHyprSignalListener workspaceRemovedListener;

// Per-workspace cache of tab order from the last destroyed group.
// Used to restore the same tab order on re-group instead of re-sorting by position
// (which is non-deterministic because destroy() re-tiles at mouse-cursor-dependent positions).
static std::unordered_map<WORKSPACEID, std::vector<PHLWINDOWREF>> s_tabOrderCache;


// Hook of CGroup::applyWindowDecosAndUpdates.
// The original adds CHyprGroupBarDecoration. We call it, then swap.
typedef void (*applyWindowDecosAndUpdatesFn)(void*, PHLWINDOW);

static void hkApplyWindowDecosAndUpdates(void* thisptr, PHLWINDOW x) {
    ((applyWindowDecosAndUpdatesFn)g_applyDecoHook->m_original)(thisptr, x);

    auto* deco = x->getDecorationByType(DECORATION_GROUPBAR);
    if (deco && deco->getDisplayName() != "HyprGroupsBar") {
        x->removeWindowDeco(deco);
        x->addWindowDeco(makeUnique<CHyprGroupsBar>(x));
    }
}

// Collect tiled windows on a workspace sorted by the layout's logical geometry.
// Uses ITarget::position() which is the layout algorithm's own assigned box —
// not pixel/rendering coordinates, deterministic after any layout recalculation.
static std::vector<PHLWINDOW> tiledOnWorkspace(WORKSPACEID wsid) {
    auto ws = g_pCompositor->getWorkspaceByID(wsid);
    if (!ws || !ws->m_space)
        return {};

    std::vector<std::pair<CBox, PHLWINDOW>> items;
    for (auto& tref : ws->m_space->targets()) {
        auto target = tref.lock();
        if (!target)
            continue;
        auto w = target->window();
        if (!w || !w->m_isMapped || w->isHidden() || w->m_isFloating)
            continue;
        if (w->m_groupRules & Desktop::View::GROUP_DENY)
            continue;
        items.push_back({target->position(), w});
    }

    // Reading order: top-to-bottom, left-to-right. Matches dwindle tree
    // traversal (children[0] = left/top, children[1] = right/bottom).
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.first.y != b.first.y)
            return a.first.y < b.first.y;
        if (a.first.x != b.first.x)
            return a.first.x < b.first.x;
        return false;
    });

    std::vector<PHLWINDOW> result;
    result.reserve(items.size());
    for (auto& [box, w] : items)
        result.push_back(w);
    return result;
}

static SDispatchResult groupAll(std::string args) {
    static auto PIGNOREGROUPLOCK = CConfigValue<Hyprlang::INT>("binds:ignore_group_lock");

    if (!*PIGNOREGROUPLOCK && g_pKeybindManager->m_groupsLocked) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprgroups] groups are locked", CHyprColor{1.0, 0.5, 0.0, 1.0}, 3000);
        return {.success = false, .error = "groups are locked"};
    }

    const auto PWINDOW = Desktop::focusState()->window();
    if (!PWINDOW)
        return {.success = false, .error = "no focused window"};

    const auto WSID = PWINDOW->workspaceID();

    // Collect all tiled windows on the workspace, including hidden group members.
    // Categorize: find the largest existing group (if any) and loose windows.
    SP<Desktop::View::CGroup>  primaryGroup;
    size_t                     primaryGroupSize = 0;
    std::vector<PHLWINDOW>     looseWindows;
    std::vector<SP<Desktop::View::CGroup>> otherGroups;

    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->m_isFloating)
            continue;
        if (w->workspaceID() != WSID)
            continue;
        if (w->m_groupRules & Desktop::View::GROUP_DENY)
            continue;
        if (w->isFullscreen())
            g_pCompositor->setWindowFullscreenInternal(w, FSMODE_NONE);

        if (!w->m_group) {
            looseWindows.push_back(w);
        } else {
            // Track the largest group as the primary one to merge into
            if (w->m_group->size() > primaryGroupSize) {
                if (primaryGroup && primaryGroup != w->m_group)
                    otherGroups.push_back(primaryGroup);
                primaryGroup     = w->m_group;
                primaryGroupSize = w->m_group->size();
            } else if (w->m_group != primaryGroup) {
                // Avoid duplicate tracking
                bool found = false;
                for (auto& g : otherGroups)
                    if (g == w->m_group) { found = true; break; }
                if (!found)
                    otherGroups.push_back(w->m_group);
            }
        }
    }

    // Already fully grouped — toggle: ungroup everything.
    if (looseWindows.empty() && otherGroups.empty() && primaryGroup) {
        // Cache the tab order for deterministic re-grouping.
        std::vector<PHLWINDOWREF> savedOrder;
        for (const auto& wref : primaryGroup->windows())
            savedOrder.push_back(wref);
        s_tabOrderCache[WSID] = std::move(savedOrder);

        auto focusedWindow = PWINDOW;

        primaryGroup->destroy();

        // Restore focus — destroy() may have cleared it
        if (focusedWindow)
            Desktop::focusState()->rawWindowFocus(focusedWindow, Desktop::FOCUS_REASON_KEYBIND);

        return {};
    }

    // Treat solo groups as loose windows — don't let a 1-member group
    // become the primary and shift tab order on subsequent groupall calls
    if (primaryGroup && primaryGroupSize <= 1) {
        for (const auto& wref : primaryGroup->windows()) {
            auto w = wref.lock();
            if (w)
                looseWindows.push_back(w);
        }
        primaryGroup->destroy();
        primaryGroup     = nullptr;
        primaryGroupSize = 0;
    }
    for (auto it = otherGroups.begin(); it != otherGroups.end();) {
        if ((*it)->size() <= 1) {
            for (const auto& wref : (*it)->windows()) {
                auto w = wref.lock();
                if (w)
                    looseWindows.push_back(w);
            }
            (*it)->destroy();
            it = otherGroups.erase(it);
        } else {
            ++it;
        }
    }

    // If there's an existing primary group, merge loose windows and other groups into it.
    // This preserves the primary group's tab order.
    if (primaryGroup) {
        // Dissolve smaller groups, collecting their members as loose windows
        for (auto& g : otherGroups) {
            for (const auto& wref : g->windows()) {
                auto w = wref.lock();
                if (w)
                    looseWindows.push_back(w);
            }
            g->destroy();
        }

        // Add loose windows to the primary group
        for (auto& w : looseWindows) {
            if (w->m_group)
                continue; // already in primary (shouldn't happen, but safe)
            primaryGroup->add(w);
        }

        // Show the focused window's tab without changing tab order
        if (primaryGroup->has(PWINDOW))
            primaryGroup->setCurrent(PWINDOW);

        return {};
    }

    // No existing group — check for cached tab order from previous ungroup,
    // otherwise create fresh with spatial sort.
    std::vector<PHLWINDOW> windows;

    auto cacheIt = s_tabOrderCache.find(WSID);
    if (cacheIt != s_tabOrderCache.end()) {
        auto currentTiled = tiledOnWorkspace(WSID);
        std::unordered_set<Desktop::View::CWindow*> currentSet;
        for (auto& w : currentTiled)
            currentSet.insert(w.get());

        // Validate cache: same windows still present?
        std::vector<PHLWINDOW> cached;
        bool valid = true;
        for (auto& wref : cacheIt->second) {
            auto w = wref.lock();
            if (!w || currentSet.find(w.get()) == currentSet.end()) {
                valid = false;
                break;
            }
            cached.push_back(w);
        }

        if (valid && cached.size() == currentTiled.size())
            windows = std::move(cached);
        else
            windows = std::move(currentTiled);

        s_tabOrderCache.erase(cacheIt);
    } else {
        windows = tiledOnWorkspace(WSID);
    }

    if (windows.size() <= 1) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprgroups] need at least 2 tiled windows to group", CHyprColor{1.0, 0.5, 0.0, 1.0}, 3000);
        return {.success = false, .error = "need at least 2 tiled windows to group"};
    }

    std::vector<PHLWINDOWREF> refs;
    refs.reserve(windows.size());
    for (auto& w : windows)
        refs.push_back(w);

    auto group = Desktop::View::CGroup::create(std::move(refs));
    if (!group)
        return {.success = false, .error = "failed to create group"};

    // Show the focused window's tab
    if (group->has(PWINDOW))
        group->setCurrent(PWINDOW);

    return {};
}

// Toggle group membership for the focused window.
// Unlike native togglegroup which destroys the entire group,
// this removes just the focused window — preserving the rest of the group.
static SDispatchResult toggleGroup(std::string args) {
    const auto PWINDOW = Desktop::focusState()->window();
    if (!PWINDOW)
        return {.success = false, .error = "window not found"};

    if (PWINDOW->isFullscreen())
        g_pCompositor->setWindowFullscreenInternal(PWINDOW, FSMODE_NONE);

    if (!PWINDOW->m_group) {
        // Not in a group — create a 1-member group (same as native).
        // CGroup::create -> init() sets w->m_group internally.
        Desktop::View::CGroup::create({PWINDOW});
    } else if (PWINDOW->m_group->size() <= 1) {
        // Solo group — destroy it (same as native)
        PWINDOW->m_group->destroy();
    } else {
        // Multi-member group — remove just this window, keep the rest grouped
        PWINDOW->m_group->remove(PWINDOW);
    }

    return {};
}

static SDispatchResult ungroupFocused(std::string args) {
    const auto PWINDOW = Desktop::focusState()->window();
    if (!PWINDOW)
        return {.success = false, .error = "no focused window"};
    if (!PWINDOW->m_group)
        return {.success = false, .error = "window is not in a group"};

    PWINDOW->m_group->destroy();
    return {};
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

#ifndef HYPRGROUPS_NO_VERSION_CHECK
    const std::string COMPOSITOR_HASH = __hyprland_api_get_hash();
    const std::string CLIENT_HASH     = __hyprland_api_get_client_hash();

    if (COMPOSITOR_HASH != CLIENT_HASH) {
        HyprlandAPI::addNotification(
            PHANDLE, "[hyprgroups] compiled for a different hyprland version; refusing to load.", CHyprColor{1.0, 0.2, 0.2, 1.0}, 10000);
        throw std::runtime_error("[hyprgroups] hyprland version mismatch");
    }
#endif

    // Mutual exclusion: splay ships its own groupbar replacement. Loading
    // both plugins causes undefined behavior (both hook the same function
    // and fight over DECORATION_GROUPBAR). Detect splay's bar display name
    // on any existing window and refuse to load.
    for (auto& w : g_pCompositor->m_windows) {
        if (!w)
            continue;
        for (const auto& deco : w->m_windowDecorations) {
            if (deco->getDecorationType() == DECORATION_GROUPBAR && deco->getDisplayName() == "SplayBar") {
                HyprlandAPI::addNotification(PHANDLE, "[hyprgroups] splay plugin is loaded — hyprgroups is incompatible with splay. Refusing to load.",
                                             CHyprColor{1.0, 0.2, 0.2, 1.0}, 10000);
                throw std::runtime_error("[hyprgroups] splay conflict");
            }
        }
    }

    using Hyprlang::INT;

    // Only register configs that the built-in doesn't have.
    // All visual configs (height, font, gradients, etc.) are read from group:groupbar:*
    HyprlandAPI::addConfigValue(handle, "plugin:hyprgroups:bar:enabled", Hyprlang::CConfigValue((INT)1));
    HyprlandAPI::addConfigValue(handle, "plugin:hyprgroups:bar:col.visible", Hyprlang::CConfigValue((INT)0xff777777));
    HyprlandAPI::addConfigValue(handle, "plugin:hyprgroups:bar:col.locked_visible", Hyprlang::CConfigValue((INT)0xffaa6622));

    HyprlandAPI::addDispatcherV2(handle, "hyprgroups:groupall", groupAll);
    HyprlandAPI::addDispatcherV2(handle, "hyprgroups:toggle", toggleGroup);
    HyprlandAPI::addDispatcherV2(handle, "hyprgroups:ungroup", ungroupFocused);

    // Hook CGroup::applyWindowDecosAndUpdates to swap in our bar at the source.
    // findFunctionsByName uses std::filesystem::canonical("/proc/self/exe") which
    // fails if the binary was updated since Hyprland started (symlink shows "deleted").
    // We fall back to dlsym(nullptr, ...) which resolves from the already-loaded binary.
    bool hooked = false;
    try {
        auto fns = HyprlandAPI::findFunctionsByName(handle, "applyWindowDecosAndUpdates");
        for (auto& fn : fns) {
            if (fn.demangled.contains("CGroup")) {
                g_applyDecoHook = HyprlandAPI::createFunctionHook(handle, fn.address, (void*)&hkApplyWindowDecosAndUpdates);
                if (g_applyDecoHook)
                    hooked = g_applyDecoHook->hook();
                break;
            }
        }
    } catch (...) {
        // /proc/self/exe resolution failed (binary updated since Hyprland started).
        // Fall back to dlsym — the symbol is already loaded in the process.
        void* addr = dlsym(nullptr, "_ZN7Desktop4View6CGroup26applyWindowDecosAndUpdatesEN9Hyprutils6Memory14CSharedPointerINS0_7CWindowEEE");
        if (addr) {
            g_applyDecoHook = HyprlandAPI::createFunctionHook(handle, addr, (void*)&hkApplyWindowDecosAndUpdates);
            if (g_applyDecoHook)
                hooked = g_applyDecoHook->hook();
        }
    }

    if (!hooked) {
        HyprlandAPI::addNotification(
            PHANDLE, "[hyprgroups] failed to hook applyWindowDecosAndUpdates; bar replacement won't work for new groups.",
            CHyprColor{1.0, 0.5, 0.0, 1.0}, 10000);
    }

    // Refresh gradient textures on config reload
    configListener = Event::bus()->m_events.config.reloaded.listen([]() { refreshHyprGroupsBarGradients(); });

    // Prune tab-order cache when a workspace is destroyed so recycled
    // workspace IDs don't inherit stale entries.
    workspaceRemovedListener = Event::bus()->m_events.workspace.removed.listen([](PHLWORKSPACEREF wsref) {
        if (auto* ws = wsref.get())
            s_tabOrderCache.erase(ws->m_id);
    });

    // Handle pre-existing groups. Don't skip hidden windows — non-current
    // group members are hidden by upstream, but they still need their bar
    // swapped. Otherwise they keep the built-in CHyprGroupBarDecoration
    // until a group operation happens to re-trigger the hook.
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_group || !w->m_isMapped)
            continue;
        auto* deco = w->getDecorationByType(DECORATION_GROUPBAR);
        if (deco && deco->getDisplayName() != "HyprGroupsBar") {
            w->removeWindowDeco(deco);
            w->addWindowDeco(makeUnique<CHyprGroupsBar>(w));
        }
    }

    return {
        .name        = "hyprgroups",
        .description = "Window group management with improved groupbar",
        .author      = "rolandtk",
        .version     = "0.1.0",
    };
}

APICALL EXPORT void PLUGIN_EXIT() {
    configListener.reset();
    workspaceRemovedListener.reset();

    // Unhook FIRST — prevents new CHyprGroupsBar instances from being created
    // between our cleanup and dlclose.
    if (g_applyDecoHook)
        g_applyDecoHook->unhook();

    // Release gradient textures before dlclose unmaps our code.
    // CGLTexture destructor handles EGL context + GL resource cleanup.
    s_tGradientActive.reset();
    s_tGradientInactive.reset();
    s_tGradientLockedActive.reset();
    s_tGradientLockedInactive.reset();

    for (auto& w : g_pCompositor->m_windows) {
        if (!w)
            continue;

        // Clean m_decosToRemove FIRST — entries may point to our decos which
        // are about to be erased (freed) from m_windowDecorations below.
        std::erase_if(w->m_decosToRemove, [](IHyprWindowDecoration* d) {
            return d->getDecorationType() == DECORATION_GROUPBAR && d->getDisplayName() == "HyprGroupsBar";
        });

        for (auto it = w->m_windowDecorations.begin(); it != w->m_windowDecorations.end();) {
            if ((*it)->getDecorationType() == DECORATION_GROUPBAR && (*it)->getDisplayName() == "HyprGroupsBar") {
                g_pDecorationPositioner->uncacheDecoration(it->get());
                it = w->m_windowDecorations.erase(it);
            } else {
                ++it;
            }
        }

        if (w->m_group && w->m_isMapped && !w->getDecorationByType(DECORATION_GROUPBAR))
            w->addWindowDeco(makeUnique<CHyprGroupBarDecoration>(w));
    }
}
