#pragma once

#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <hyprland/src/render/decorations/CHyprGroupBarDecoration.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <vector>

// Fork of CHyprGroupBarDecoration with 3-state coloring:
// active (focused), visible (current tab in unfocused group), inactive (hidden tabs).
// Reads visual configs from group:groupbar:* (the built-in config namespace)
// so the user's existing config works unchanged.
class CHyprGroupsBar : public IHyprWindowDecoration {
  public:
    CHyprGroupsBar(PHLWINDOW);
    virtual ~CHyprGroupsBar() = default;

    SDecorationPositioningInfo getPositioningInfo() override;
    void                      onPositioningReply(const SDecorationPositioningReply& reply) override;
    void                      draw(PHLMONITOR, float const& a) override;
    eDecorationType           getDecorationType() override;
    void                      updateWindow(PHLWINDOW) override;
    void                      damageEntire() override;
    bool                      onInputOnDeco(const eInputType, const Vector2D&, std::any = {}) override;
    eDecorationLayer          getDecorationLayer() override;
    uint64_t                  getDecorationFlags() override;
    std::string               getDisplayName() override;

  private:
    CBox assignedBoxGlobal();
    bool visible();

    CTitleTex* textureFromTitle(const std::string&);
    void       invalidateTextures();

    bool onBeginWindowDragOnDeco(const Vector2D&);
    bool onEndWindowDragOnDeco(const Vector2D&, PHLWINDOW);
    bool onMouseButtonOnDeco(const Vector2D&, const IPointer::SButtonEvent&);
    bool onScrollOnDeco(const Vector2D&, const IPointer::SAxisEvent);

    PHLWINDOWREF              m_window;
    CBox                      m_assignedBox = {0};
    std::vector<PHLWINDOWREF> m_dwGroupMembers;
    float                     m_barWidth  = 0;
    float                     m_barHeight = 0;
    bool                      m_bLastVisibilityStatus = true;

    struct STitleTexs {
        std::vector<UP<CTitleTex>> titleTexs;
    } m_titleTexs;
};

void refreshHyprGroupsBarGradients();

// Gradient textures owned by bar.cpp, need cleanup in PLUGIN_EXIT
extern SP<Render::ITexture> s_tGradientActive;
extern SP<Render::ITexture> s_tGradientInactive;
extern SP<Render::ITexture> s_tGradientLockedActive;
extern SP<Render::ITexture> s_tGradientLockedInactive;
