#include "bar.hpp"
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/KeybindManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/decorations/CHyprGroupBarDecoration.hpp>
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>

#include <algorithm>
#include <dlfcn.h>
#include <vector>

static HANDLE              PHANDLE         = nullptr;
static CFunctionHook*      g_applyDecoHook = nullptr;
static CHyprSignalListener configListener;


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

static std::vector<PHLWINDOW> tiledOnWorkspace(WORKSPACEID wsid) {
    std::vector<PHLWINDOW> result;
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_isMapped || w->isHidden() || w->m_isFloating)
            continue;
        if (w->workspaceID() != wsid)
            continue;
        if (w->m_groupRules & Desktop::View::GROUP_DENY)
            continue;
        result.push_back(w);
    }

    std::sort(result.begin(), result.end(), [](const PHLWINDOW& a, const PHLWINDOW& b) {
        const auto posA = a->m_realPosition->goal();
        const auto posB = b->m_realPosition->goal();
        if (posA.y != posB.y)
            return posA.y < posB.y;
        if (posA.x != posB.x)
            return posA.x < posB.x;
        return a.get() < b.get(); // stable tiebreaker
    });

    return result;
}

static SDispatchResult groupAll(std::string args) {
    static auto PIGNOREGROUPLOCK = CConfigValue<Hyprlang::INT>("binds:ignore_group_lock");

    if (!*PIGNOREGROUPLOCK && g_pKeybindManager->m_groupsLocked)
        return {.success = false, .error = "groups are locked"};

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

    // Already fully grouped — no-op
    if (looseWindows.empty() && otherGroups.empty() && primaryGroup)
        return {};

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

        // Preserve focus
        if (primaryGroup->has(PWINDOW)) {
            primaryGroup->setCurrent(PWINDOW);
            Desktop::focusState()->rawWindowFocus(PWINDOW, Desktop::FOCUS_REASON_KEYBIND);
        }

        return {};
    }

    // No existing group — create fresh from all loose windows (sorted by position)
    auto windows = tiledOnWorkspace(WSID);

    if (windows.size() <= 1)
        return {.success = false, .error = "need at least 2 tiled windows to group"};

    std::vector<PHLWINDOWREF> refs;
    refs.reserve(windows.size());
    for (auto& w : windows)
        refs.push_back(w);

    auto group = Desktop::View::CGroup::create(std::move(refs));
    if (!group)
        return {.success = false, .error = "failed to create group"};

    if (group->has(PWINDOW)) {
        group->setCurrent(PWINDOW);
        Desktop::focusState()->rawWindowFocus(PWINDOW, Desktop::FOCUS_REASON_KEYBIND);
    } else if (auto head = group->head()) {
        group->setCurrent(head);
        Desktop::focusState()->rawWindowFocus(head, Desktop::FOCUS_REASON_KEYBIND);
    }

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
        // Not in a group — create a 1-member group (same as native)
        PWINDOW->m_group = Desktop::View::CGroup::create({PWINDOW});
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

    // Handle pre-existing groups
    for (auto& w : g_pCompositor->m_windows) {
        if (!w || !w->m_group || !w->m_isMapped || w->isHidden())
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

    // Unhook FIRST — prevents new CHyprGroupsBar instances from being created
    // between our cleanup and dlclose.
    if (g_applyDecoHook)
        g_applyDecoHook->unhook();

    // Destroy gradient textures before dlclose unmaps our code.
    if (g_pHyprRenderer && s_tGradientActive->m_texID != 0) {
        g_pHyprRenderer->makeEGLCurrent();
        s_tGradientActive->destroyTexture();
        s_tGradientInactive->destroyTexture();
        s_tGradientLockedActive->destroyTexture();
        s_tGradientLockedInactive->destroyTexture();
    }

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
