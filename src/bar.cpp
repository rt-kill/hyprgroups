// Fork of CHyprGroupBarDecoration with 3-state coloring.
// Reads ALL visual configs from group:groupbar:* so the user's existing config works.
// Only additions: plugin:hyprgroups:bar:enabled, col.visible, col.locked_visible.

#include "bar.hpp"
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/view/Window.hpp>
#include <hyprland/src/managers/KeybindManager.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/pass/RectPassElement.hpp>
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <algorithm>
#include <linux/input-event-codes.h>
#include <pango/pangocairo.h>

// Our own gradient textures (separate from the built-in's statics).
// Non-static: PLUGIN_EXIT needs access to destroy them before dlclose.
// Null-init: created lazily in refreshHyprGroupsBarGradients() since
// g_pHyprRenderer isn't available at static init time.
SP<Render::ITexture> s_tGradientActive;
SP<Render::ITexture> s_tGradientInactive;
SP<Render::ITexture> s_tGradientLockedActive;
SP<Render::ITexture> s_tGradientLockedInactive;

constexpr int BAR_TEXT_PAD = 2;

CHyprGroupsBar::CHyprGroupsBar(PHLWINDOW pWindow) : IHyprWindowDecoration(pWindow), m_window(pWindow) {
    static auto PENABLED   = CConfigValue<Hyprlang::INT>("plugin:hyprgroups:bar:enabled");
    static auto PGRADIENTS = CConfigValue<Hyprlang::INT>("group:groupbar:gradients");

    if ((!s_tGradientActive || !s_tGradientActive->ok()) && *PENABLED && *PGRADIENTS)
        refreshHyprGroupsBarGradients();
}

bool CHyprGroupsBar::visible() {
    static auto PENABLED = CConfigValue<Hyprlang::INT>("plugin:hyprgroups:bar:enabled");
    return *PENABLED && m_window->m_ruleApplicator->decorate().valueOrDefault();
}

SDecorationPositioningInfo CHyprGroupsBar::getPositioningInfo() {
    static auto PHEIGHT          = CConfigValue<Hyprlang::INT>("group:groupbar:height");
    static auto PINDICATORGAP    = CConfigValue<Hyprlang::INT>("group:groupbar:indicator_gap");
    static auto PINDICATORHEIGHT = CConfigValue<Hyprlang::INT>("group:groupbar:indicator_height");
    static auto PRENDERTITLES    = CConfigValue<Hyprlang::INT>("group:groupbar:render_titles");
    static auto PGRADIENTS       = CConfigValue<Hyprlang::INT>("group:groupbar:gradients");
    static auto PPRIORITY        = CConfigValue<Hyprlang::INT>("group:groupbar:priority");
    static auto PSTACKED         = CConfigValue<Hyprlang::INT>("group:groupbar:stacked");
    static auto POUTERGAP        = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_out");
    static auto PKEEPUPPERGAP    = CConfigValue<Hyprlang::INT>("group:groupbar:keep_upper_gap");

    SDecorationPositioningInfo info;
    info.policy   = DECORATION_POSITION_STICKY;
    info.edges    = DECORATION_EDGE_TOP;
    info.priority = *PPRIORITY;
    info.reserved = true;

    if (visible()) {
        if (*PSTACKED) {
            const auto ONEBARHEIGHT = *POUTERGAP + *PINDICATORHEIGHT + *PINDICATORGAP + (*PGRADIENTS || *PRENDERTITLES ? *PHEIGHT : 0);
            info.desiredExtents     = {{0, (ONEBARHEIGHT * m_dwGroupMembers.size()) + (*PKEEPUPPERGAP * *POUTERGAP)}, {0, 0}};
        } else
            info.desiredExtents = {{0, *POUTERGAP * (1 + *PKEEPUPPERGAP) + *PINDICATORHEIGHT + *PINDICATORGAP + (*PGRADIENTS || *PRENDERTITLES ? *PHEIGHT : 0)}, {0, 0}};
    } else
        info.desiredExtents = {{0, 0}, {0, 0}};
    return info;
}

void CHyprGroupsBar::onPositioningReply(const SDecorationPositioningReply& reply) {
    m_assignedBox = reply.assignedGeometry;
}

eDecorationType CHyprGroupsBar::getDecorationType() {
    return DECORATION_GROUPBAR;
}

void CHyprGroupsBar::updateWindow(PHLWINDOW pWindow) {
    if (!m_window->m_group) {
        m_window->removeWindowDeco(this);
        return;
    }

    m_dwGroupMembers.clear();
    for (const auto& w : m_window->m_group->windows())
        m_dwGroupMembers.emplace_back(w);

    damageEntire();

    if (m_dwGroupMembers.empty()) {
        m_window->removeWindowDeco(this);
        return;
    }
}

void CHyprGroupsBar::damageEntire() {
    auto box = assignedBoxGlobal();
    box.translate(m_window->m_floatingOffset);
    g_pHyprRenderer->damageBox(box);
}

void CHyprGroupsBar::draw(PHLMONITOR pMonitor, float const& a) {
    if (!m_window->m_group)
        return;

    int barsToDraw = m_dwGroupMembers.size();
    if (barsToDraw == 0)
        return;

    const bool VISIBLE = visible();

    if (VISIBLE != m_bLastVisibilityStatus) {
        m_bLastVisibilityStatus = VISIBLE;
        g_pDecorationPositioner->repositionDeco(this);
    }

    if (!VISIBLE)
        return;

    static auto PRENDERTITLES              = CConfigValue<Hyprlang::INT>("group:groupbar:render_titles");
    static auto PTITLEFONTSIZE             = CConfigValue<Hyprlang::INT>("group:groupbar:font_size");
    static auto PHEIGHT                    = CConfigValue<Hyprlang::INT>("group:groupbar:height");
    static auto PINDICATORGAP              = CConfigValue<Hyprlang::INT>("group:groupbar:indicator_gap");
    static auto PINDICATORHEIGHT           = CConfigValue<Hyprlang::INT>("group:groupbar:indicator_height");
    static auto PGRADIENTS                 = CConfigValue<Hyprlang::INT>("group:groupbar:gradients");
    static auto PSTACKED                   = CConfigValue<Hyprlang::INT>("group:groupbar:stacked");
    static auto PROUNDING                  = CConfigValue<Hyprlang::INT>("group:groupbar:rounding");
    static auto PROUNDINGPOWER             = CConfigValue<Hyprlang::FLOAT>("group:groupbar:rounding_power");
    static auto PGRADIENTROUNDING          = CConfigValue<Hyprlang::INT>("group:groupbar:gradient_rounding");
    static auto PGRADIENTROUNDINGPOWER     = CConfigValue<Hyprlang::FLOAT>("group:groupbar:gradient_rounding_power");
    static auto PGRADIENTROUNDINGONLYEDGES = CConfigValue<Hyprlang::INT>("group:groupbar:gradient_round_only_edges");
    static auto PROUNDONLYEDGES            = CConfigValue<Hyprlang::INT>("group:groupbar:round_only_edges");
    static auto PGROUPCOLACTIVE            = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.active");
    static auto PGROUPCOLINACTIVE          = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.inactive");
    static auto PGROUPCOLACTIVELOCKED      = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.locked_active");
    static auto PGROUPCOLINACTIVELOCKED    = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.locked_inactive");
    static auto POUTERGAP                  = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_out");
    static auto PINNERGAP                  = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_in");
    static auto PKEEPUPPERGAP              = CConfigValue<Hyprlang::INT>("group:groupbar:keep_upper_gap");
    static auto PTEXTOFFSET                = CConfigValue<Hyprlang::INT>("group:groupbar:text_offset");
    static auto PTEXTPADDING               = CConfigValue<Hyprlang::INT>("group:groupbar:text_padding");
    static auto PBLUR                      = CConfigValue<Hyprlang::INT>("group:groupbar:blur");

    // Our custom visible-tab colors
    static auto PCOLVISIBLE       = CConfigValue<Hyprlang::INT>("plugin:hyprgroups:bar:col.visible");
    static auto PCOLLOCKEDVISIBLE = CConfigValue<Hyprlang::INT>("plugin:hyprgroups:bar:col.locked_visible");

    auto* const GROUPCOLACTIVE         = sc<Config::CGradientValueData*>(PGROUPCOLACTIVE.ptr());
    auto* const GROUPCOLINACTIVE       = sc<Config::CGradientValueData*>(PGROUPCOLINACTIVE.ptr());
    auto* const GROUPCOLACTIVELOCKED   = sc<Config::CGradientValueData*>(PGROUPCOLACTIVELOCKED.ptr());
    auto* const GROUPCOLINACTIVELOCKED = sc<Config::CGradientValueData*>(PGROUPCOLINACTIVELOCKED.ptr());

    const auto ASSIGNEDBOX = assignedBoxGlobal();

    const auto ONEBARHEIGHT = *POUTERGAP + *PINDICATORHEIGHT + *PINDICATORGAP + (*PGRADIENTS || *PRENDERTITLES ? *PHEIGHT : 0);
    m_barWidth              = *PSTACKED ? ASSIGNEDBOX.w : (ASSIGNEDBOX.w - *PINNERGAP * (barsToDraw - 1)) / barsToDraw;
    m_barHeight             = *PSTACKED ? ((ASSIGNEDBOX.h - *POUTERGAP * *PKEEPUPPERGAP) - *POUTERGAP * (barsToDraw)) / barsToDraw : ASSIGNEDBOX.h - *POUTERGAP * *PKEEPUPPERGAP;

    const auto DESIREDHEIGHT = *PSTACKED ? (ONEBARHEIGHT * m_dwGroupMembers.size()) + *POUTERGAP * *PKEEPUPPERGAP : *POUTERGAP * (1 + *PKEEPUPPERGAP) + ONEBARHEIGHT;
    if (DESIREDHEIGHT != ASSIGNEDBOX.h)
        g_pDecorationPositioner->repositionDeco(this);

    float xoff = 0;
    float yoff = 0;
    bool  blur = *PBLUR != 0;

    const bool GROUPLOCKED = m_window->m_group->locked() || g_pKeybindManager->m_groupsLocked;
    const auto FOCUSED     = Desktop::focusState()->window();
    const auto CURRENT     = m_window->m_group->current();

    const auto* const PCOLACTIVE   = GROUPLOCKED ? GROUPCOLACTIVELOCKED : GROUPCOLACTIVE;
    const auto* const PCOLINACTIVE = GROUPLOCKED ? GROUPCOLINACTIVELOCKED : GROUPCOLINACTIVE;

    for (int i = 0; i < barsToDraw; ++i) {
        const auto WINDOWINDEX = *PSTACKED ? m_dwGroupMembers.size() - i - 1 : i;
        auto       tabWindow   = m_dwGroupMembers[WINDOWINDEX].lock();
        if (!tabWindow) {
            // Advance offset even for expired refs so remaining tabs don't shift
            if (*PSTACKED)
                yoff += ONEBARHEIGHT;
            else
                xoff += *PINNERGAP + m_barWidth;
            continue;
        }

        // === Indicator bar ===
        CBox rect = {ASSIGNEDBOX.x + xoff - pMonitor->m_position.x + m_window->m_floatingOffset.x,
                     ASSIGNEDBOX.y + ASSIGNEDBOX.h - floor(yoff) - *PINDICATORHEIGHT - *POUTERGAP - pMonitor->m_position.y + m_window->m_floatingOffset.y, m_barWidth,
                     *PINDICATORHEIGHT};
        rect.scale(pMonitor->m_scale).round();

        // 3-state color: active (focused) / visible (current in unfocused group) / inactive
        CHyprColor color;
        if (tabWindow == FOCUSED)
            color = PCOLACTIVE->m_colors[0];
        else if (tabWindow == CURRENT)
            color = CHyprColor(GROUPLOCKED ? *PCOLLOCKEDVISIBLE : *PCOLVISIBLE);
        else
            color = PCOLINACTIVE->m_colors[0];
        color.a *= a;

        if (!rect.empty()) {
            CRectPassElement::SRectData rectdata;
            rectdata.color = color;
            rectdata.blur  = blur;
            rectdata.box   = rect;
            if (*PROUNDING) {
                rectdata.round         = *PROUNDING;
                rectdata.roundingPower = *PROUNDINGPOWER;
                if (*PROUNDONLYEDGES && barsToDraw > 1) {
                    rectdata.round      = 0;
                    const double offset = *PROUNDING * 2;
                    if (i == 0) {
                        rectdata.round   = *PROUNDING;
                        rectdata.clipBox = rect;
                        rectdata.box     = CBox{rect.pos(), Vector2D{rect.w + offset, rect.h}};
                    } else if (i == barsToDraw - 1) {
                        rectdata.round   = *PROUNDING;
                        rectdata.clipBox = rect;
                        rectdata.box     = CBox{rect.pos() - Vector2D{offset, 0.F}, Vector2D{rect.w + offset, rect.h}};
                    }
                }
            }
            g_pHyprRenderer->m_renderPass.add(makeUnique<CRectPassElement>(rectdata));
        }

        // === Gradient / title body ===
        rect = {ASSIGNEDBOX.x + xoff - pMonitor->m_position.x + m_window->m_floatingOffset.x,
                ASSIGNEDBOX.y + ASSIGNEDBOX.h - floor(yoff) - ONEBARHEIGHT - pMonitor->m_position.y + m_window->m_floatingOffset.y, m_barWidth,
                (*PGRADIENTS || *PRENDERTITLES ? *PHEIGHT : 0)};
        rect.scale(pMonitor->m_scale);

        if (!rect.empty()) {
            if (*PGRADIENTS) {
                if (tabWindow == CURRENT && tabWindow != FOCUSED) {
                    // Visible state: flat color body (distinct from active/inactive gradients)
                    CHyprColor bodyColor = CHyprColor(GROUPLOCKED ? *PCOLLOCKEDVISIBLE : *PCOLVISIBLE);
                    bodyColor.a *= a;
                    CRectPassElement::SRectData bodydata;
                    bodydata.color = bodyColor;
                    bodydata.blur  = blur;
                    bodydata.box   = rect; // already scaled by pMonitor->m_scale above
                    if (*PGRADIENTROUNDING) {
                        bodydata.round         = *PGRADIENTROUNDING;
                        bodydata.roundingPower = *PGRADIENTROUNDINGPOWER;
                        if (*PGRADIENTROUNDINGONLYEDGES && barsToDraw > 1) {
                            bodydata.round          = 0;
                            const double offset = *PGRADIENTROUNDING * 2;
                            if (i == 0) {
                                bodydata.round   = *PGRADIENTROUNDING;
                                bodydata.clipBox = rect;
                                bodydata.box     = CBox{rect.pos(), Vector2D{rect.w + offset, rect.h}};
                            } else if (i == barsToDraw - 1) {
                                bodydata.round   = *PGRADIENTROUNDING;
                                bodydata.clipBox = rect;
                                bodydata.box     = CBox{rect.pos() - Vector2D{offset, 0.F}, Vector2D{rect.w + offset, rect.h}};
                            }
                        }
                    }
                    g_pHyprRenderer->m_renderPass.add(makeUnique<CRectPassElement>(bodydata));
                } else {
                    const auto GRADIENTTEX = (tabWindow == FOCUSED ? (GROUPLOCKED ? s_tGradientLockedActive : s_tGradientActive) :
                                                                     (GROUPLOCKED ? s_tGradientLockedInactive : s_tGradientInactive));
                    if (GRADIENTTEX && GRADIENTTEX->ok()) {
                        CTexPassElement::SRenderData data;
                        data.tex  = GRADIENTTEX;
                        data.blur = blur;
                        data.box  = rect;
                        data.a    = a;
                        if (*PGRADIENTROUNDING) {
                            data.round         = *PGRADIENTROUNDING;
                            data.roundingPower = *PGRADIENTROUNDINGPOWER;
                            if (*PGRADIENTROUNDINGONLYEDGES && barsToDraw > 1) {
                                data.round          = 0;
                                const double offset = *PGRADIENTROUNDING * 2;
                                if (i == 0) {
                                    data.round   = *PGRADIENTROUNDING;
                                    data.clipBox = rect;
                                    data.box     = CBox{rect.pos(), Vector2D{rect.w + offset, rect.h}};
                                } else if (i == barsToDraw - 1) {
                                    data.round   = *PGRADIENTROUNDING;
                                    data.clipBox = rect;
                                    data.box     = CBox{rect.pos() - Vector2D{offset, 0.F}, Vector2D{rect.w + offset, rect.h}};
                                }
                            }
                        }
                        g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(data));
                    }
                }
            }

            if (*PRENDERTITLES && tabWindow) {
                CTitleTex* pTitleTex = textureFromTitle(tabWindow->m_title);

                if (!pTitleTex)
                    pTitleTex =
                        m_titleTexs.titleTexs
                            .emplace_back(makeUnique<CTitleTex>(
                                tabWindow,
                                Vector2D{(m_barWidth - (*PTEXTPADDING * 2)) * pMonitor->m_scale, (*PTITLEFONTSIZE + 2L * BAR_TEXT_PAD) * pMonitor->m_scale}, pMonitor->m_scale))
                            .get();

                // 3-state title: active text for focused AND visible tabs, inactive for hidden
                SP<Render::ITexture> titleTex;
                if (tabWindow == FOCUSED || tabWindow == CURRENT)
                    titleTex = GROUPLOCKED ? pTitleTex->m_texLockedActive : pTitleTex->m_texActive;
                else
                    titleTex = GROUPLOCKED ? pTitleTex->m_texLockedInactive : pTitleTex->m_texInactive;

                rect.y += std::ceil(((rect.height - titleTex->m_size.y) / 2.0) - (*PTEXTOFFSET * pMonitor->m_scale));
                rect.height = titleTex->m_size.y;
                rect.width  = titleTex->m_size.x;
                rect.x += std::round((((m_barWidth + *PTEXTPADDING) * pMonitor->m_scale) / 2.0) - ((titleTex->m_size.x + *PTEXTPADDING) / 2.0));
                rect.round();

                CTexPassElement::SRenderData data;
                data.tex = titleTex;
                data.box = rect;
                data.a   = a;
                g_pHyprRenderer->m_renderPass.add(makeUnique<CTexPassElement>(std::move(data)));
            }
        }

        if (*PSTACKED)
            yoff += ONEBARHEIGHT;
        else
            xoff += *PINNERGAP + m_barWidth;
    }

    invalidateTextures();
}

CTitleTex* CHyprGroupsBar::textureFromTitle(const std::string& title) {
    for (auto const& tex : m_titleTexs.titleTexs) {
        if (tex->m_content == title)
            return tex.get();
    }
    return nullptr;
}

void CHyprGroupsBar::invalidateTextures() {
    m_titleTexs.titleTexs.clear();
}

// Render a gradient into a cairo surface and return it as a texture.
// Uses the renderer's createTexture(cairo_surface) factory, which handles
// pixel format conversion (BGRA→RGBA swizzle) internally.
static SP<Render::ITexture> renderGradient(Config::CGradientValueData* grad) {
    if (!Desktop::focusState()->monitor())
        return nullptr;

    const Vector2D& bufferSize = Desktop::focusState()->monitor()->m_pixelSize;

    const auto CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, bufferSize.x, bufferSize.y);
    const auto CAIRO        = cairo_create(CAIROSURFACE);

    cairo_save(CAIRO);
    cairo_set_operator(CAIRO, CAIRO_OPERATOR_CLEAR);
    cairo_paint(CAIRO);
    cairo_restore(CAIRO);

    cairo_pattern_t* pattern = cairo_pattern_create_linear(0, 0, 0, bufferSize.y);

    for (unsigned long i = 0; i < grad->m_colors.size(); i++) {
        cairo_pattern_add_color_stop_rgba(pattern, 1 - sc<double>(i + 1) / (grad->m_colors.size() + 1), grad->m_colors[i].r, grad->m_colors[i].g, grad->m_colors[i].b,
                                          grad->m_colors[i].a);
    }

    cairo_rectangle(CAIRO, 0, 0, bufferSize.x, bufferSize.y);
    cairo_set_source(CAIRO, pattern);
    cairo_fill(CAIRO);
    cairo_pattern_destroy(pattern);

    cairo_surface_flush(CAIROSURFACE);

    auto tex = g_pHyprRenderer->createTexture(CAIROSURFACE);

    cairo_destroy(CAIRO);
    cairo_surface_destroy(CAIROSURFACE);

    if (tex) {
        tex->bind();
        tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    }
    return tex;
}

void refreshHyprGroupsBarGradients() {
    static auto PENABLED   = CConfigValue<Hyprlang::INT>("plugin:hyprgroups:bar:enabled");
    static auto PGRADIENTS = CConfigValue<Hyprlang::INT>("group:groupbar:gradients");

    static auto PGROUPCOLACTIVE         = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.active");
    static auto PGROUPCOLINACTIVE       = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.inactive");
    static auto PGROUPCOLACTIVELOCKED   = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.locked_active");
    static auto PGROUPCOLINACTIVELOCKED = CConfigValue<Config::IComplexConfigValue>("group:groupbar:col.locked_inactive");
    auto* const GROUPCOLACTIVE          = sc<Config::CGradientValueData*>(PGROUPCOLACTIVE.ptr());
    auto* const GROUPCOLINACTIVE        = sc<Config::CGradientValueData*>(PGROUPCOLINACTIVE.ptr());
    auto* const GROUPCOLACTIVELOCKED    = sc<Config::CGradientValueData*>(PGROUPCOLACTIVELOCKED.ptr());
    auto* const GROUPCOLINACTIVELOCKED  = sc<Config::CGradientValueData*>(PGROUPCOLINACTIVELOCKED.ptr());

    if (!g_pHyprRenderer)
        return;

    // Release old textures — CGLTexture destructor handles GL cleanup
    s_tGradientActive.reset();
    s_tGradientInactive.reset();
    s_tGradientLockedActive.reset();
    s_tGradientLockedInactive.reset();

    if (!*PENABLED || !*PGRADIENTS)
        return;

    s_tGradientActive         = renderGradient(GROUPCOLACTIVE);
    s_tGradientInactive       = renderGradient(GROUPCOLINACTIVE);
    s_tGradientLockedActive   = renderGradient(GROUPCOLACTIVELOCKED);
    s_tGradientLockedInactive = renderGradient(GROUPCOLINACTIVELOCKED);
}

bool CHyprGroupsBar::onBeginWindowDragOnDeco(const Vector2D& pos) {
    static auto PSTACKED  = CConfigValue<Hyprlang::INT>("group:groupbar:stacked");
    static auto POUTERGAP = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_out");
    static auto PINNERGAP = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_in");
    if (m_window->m_group->size() == 1)
        return false;

    const float BARRELATIVEX = pos.x - assignedBoxGlobal().x;
    const float BARRELATIVEY = pos.y - assignedBoxGlobal().y;
    const int   WINDOWINDEX  = std::clamp(*PSTACKED ? (int)(BARRELATIVEY / (m_barHeight + *POUTERGAP)) : (int)((BARRELATIVEX) / (m_barWidth + *PINNERGAP)),
                                          0, std::max(0, (int)m_dwGroupMembers.size() - 1));

    if (!*PSTACKED && (BARRELATIVEX - (m_barWidth + *PINNERGAP) * WINDOWINDEX > m_barWidth))
        return false;
    if (*PSTACKED && (BARRELATIVEY - (m_barHeight + *POUTERGAP) * WINDOWINDEX < *POUTERGAP))
        return false;

    PHLWINDOW pWindow = m_window->m_group->fromIndex(WINDOWINDEX);
    if (!pWindow)
        return false;

    const auto& GROUP = m_window->m_group;

    GROUP->remove(pWindow);
    g_layoutManager->dragController()->dragBegin(pWindow->layoutTarget(), MBIND_MOVE);

    if (!g_pCompositor->isWindowActive(pWindow))
        Desktop::focusState()->rawWindowFocus(pWindow, Desktop::FOCUS_REASON_CLICK);

    return true;
}

bool CHyprGroupsBar::onEndWindowDragOnDeco(const Vector2D& pos, PHLWINDOW pDraggedWindow) {
    static auto PDRAGINTOGROUP                   = CConfigValue<Hyprlang::INT>("group:drag_into_group");
    static auto PMERGEFLOATEDINTOTILEDONGROUPBAR = CConfigValue<Hyprlang::INT>("group:merge_floated_into_tiled_on_groupbar");
    static auto PMERGEGROUPSONGROUPBAR           = CConfigValue<Hyprlang::INT>("group:merge_groups_on_groupbar");
    const bool  FLOATEDINTOTILED                 = !m_window->m_isFloating && !g_layoutManager->dragController()->draggingTiled();

    if (!pDraggedWindow->canBeGroupedInto(m_window->m_group) || (*PDRAGINTOGROUP != 1 && *PDRAGINTOGROUP != 2) || (FLOATEDINTOTILED && !*PMERGEFLOATEDINTOTILEDONGROUPBAR) ||
        (!*PMERGEGROUPSONGROUPBAR && pDraggedWindow->m_group))
        return false;

    m_window->m_group->add(pDraggedWindow);
    // CGroup::add -> applyWindowDecosAndUpdates (hooked) -> our bar replaces built-in.
    // Safety net: if the hook didn't fire, ensure the window has a groupbar.
    if (!pDraggedWindow->getDecorationByType(DECORATION_GROUPBAR))
        pDraggedWindow->addWindowDeco(makeUnique<CHyprGroupsBar>(pDraggedWindow));

    return true;
}

bool CHyprGroupsBar::onMouseButtonOnDeco(const Vector2D& pos, const IPointer::SButtonEvent& e) {
    static auto PSTACKED  = CConfigValue<Hyprlang::INT>("group:groupbar:stacked");
    static auto POUTERGAP = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_out");
    static auto PINNERGAP = CConfigValue<Hyprlang::INT>("group:groupbar:gaps_in");
    if (m_window->isEffectiveInternalFSMode(FSMODE_FULLSCREEN))
        return true;

    const float BARRELATIVEX = pos.x - assignedBoxGlobal().x;
    const float BARRELATIVEY = pos.y - assignedBoxGlobal().y;
    const int   WINDOWINDEX  = std::clamp(*PSTACKED ? (int)(BARRELATIVEY / (m_barHeight + *POUTERGAP)) : (int)((BARRELATIVEX) / (m_barWidth + *PINNERGAP)),
                                          0, std::max(0, (int)m_dwGroupMembers.size() - 1));
    static auto PFOLLOWMOUSE = CConfigValue<Hyprlang::INT>("input:follow_mouse");

    if (e.button == BTN_MIDDLE) {
        static auto     PMIDDLECLICKCLOSE = CConfigValue<Hyprlang::INT>("group:groupbar:middle_click_close");
        static Vector2D pressedCursorPos;
        if (!*PMIDDLECLICKCLOSE)
            return true;
        if (e.state == WL_POINTER_BUTTON_STATE_PRESSED)
            pressedCursorPos = pos;
        else if (e.state == WL_POINTER_BUTTON_STATE_RELEASED && pressedCursorPos == pos) {
            auto w = m_window->m_group->fromIndex(WINDOWINDEX);
            if (w)
                g_pXWaylandManager->sendCloseWindow(w);
        }
        return true;
    }

    if (e.state != WL_POINTER_BUTTON_STATE_PRESSED)
        return true;

    const auto TABPAD   = !*PSTACKED && (BARRELATIVEX - (m_barWidth + *PINNERGAP) * WINDOWINDEX > m_barWidth);
    const auto STACKPAD = *PSTACKED && (BARRELATIVEY - (m_barHeight + *POUTERGAP) * WINDOWINDEX < *POUTERGAP);
    if (TABPAD || STACKPAD) {
        if (!g_pCompositor->isWindowActive(m_window.lock()))
            Desktop::focusState()->rawWindowFocus(m_window.lock(), Desktop::FOCUS_REASON_CLICK);
        return true;
    }

    PHLWINDOW pWindow = m_window->m_group->fromIndex(WINDOWINDEX);
    if (!pWindow)
        return true;

    if (pWindow != m_window)
        pWindow->m_group->setCurrent(pWindow);

    if (!g_pCompositor->isWindowActive(pWindow) && *PFOLLOWMOUSE != 3)
        Desktop::focusState()->rawWindowFocus(pWindow, Desktop::FOCUS_REASON_CLICK);

    if (pWindow->m_isFloating)
        g_pCompositor->changeWindowZOrder(pWindow, true);

    return true;
}

bool CHyprGroupsBar::onScrollOnDeco(const Vector2D& pos, const IPointer::SAxisEvent e) {
    static auto PGROUPBARSCROLLING = CConfigValue<Hyprlang::INT>("group:groupbar:scrolling");
    if (!*PGROUPBARSCROLLING || !m_window->m_group)
        return false;

    if (e.delta > 0)
        m_window->m_group->moveCurrent(true);
    else
        m_window->m_group->moveCurrent(false);

    return true;
}

bool CHyprGroupsBar::onInputOnDeco(const eInputType type, const Vector2D& mouseCoords, std::any data) {
    switch (type) {
        case INPUT_TYPE_AXIS: return onScrollOnDeco(mouseCoords, std::any_cast<const IPointer::SAxisEvent>(data));
        case INPUT_TYPE_BUTTON: return onMouseButtonOnDeco(mouseCoords, std::any_cast<const IPointer::SButtonEvent&>(data));
        case INPUT_TYPE_DRAG_START: return onBeginWindowDragOnDeco(mouseCoords);
        case INPUT_TYPE_DRAG_END: return onEndWindowDragOnDeco(mouseCoords, std::any_cast<PHLWINDOW>(data));
        default: return false;
    }
}

eDecorationLayer CHyprGroupsBar::getDecorationLayer() {
    return DECORATION_LAYER_OVER;
}

uint64_t CHyprGroupsBar::getDecorationFlags() {
    return DECORATION_ALLOWS_MOUSE_INPUT;
}

std::string CHyprGroupsBar::getDisplayName() {
    return "HyprGroupsBar";
}

CBox CHyprGroupsBar::assignedBoxGlobal() {
    CBox box = m_assignedBox;
    box.translate(g_pDecorationPositioner->getEdgeDefinedPoint(DECORATION_EDGE_TOP, m_window));

    const auto PWORKSPACE = m_window->m_workspace;
    if (PWORKSPACE && !m_window->m_pinned)
        box.translate(PWORKSPACE->m_renderOffset->value());

    return box.round();
}
