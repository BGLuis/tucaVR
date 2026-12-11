#pragma once

#include <array>
#include <cstddef>

namespace vrplayer {

// Valores espelham currentHitPanel em vr_player_input_vulkan.h.
enum class Panel { None = 0, Ui = 1, Controls = 2, Modal = 3, Browser = 4 };

// One value per UI panel; a negative value means the panel is absent (not drawn, or not hit).
struct PerPanel {
    float ui = -1.0f;
    float controls = -1.0f;
    float browser = -1.0f;
    float modal = -1.0f;

    float Of(Panel panel) const {
        switch (panel) {
        case Panel::Ui:
            return ui;
        case Panel::Controls:
            return controls;
        case Panel::Browser:
            return browser;
        case Panel::Modal:
            return modal;
        default:
            return -1.0f;
        }
    }
};

struct PanelLayerOrder {
    std::array<Panel, 4> backToFront{};
    std::size_t count = 0;
};

// OpenXR composites layers in submission order with the painter's algorithm and no depth test
// (OpenXR 1.1 spec, section 10.6 "Compositing"): a farther panel submitted later covers a nearer
// one. So the panels go from the farthest to the nearest, by their distance to the head. On equal
// distance the later one in Ui, Controls, Modal, Browser is drawn in front. `pinnedFront` is drawn
// last whatever its distance: the centered modal owns the input focus while it is open.
inline PanelLayerOrder OrderPanelsBackToFront(const PerPanel &distanceToHead, Panel pinnedFront = Panel::None) {
    PanelLayerOrder order;
    for (Panel panel : {Panel::Ui, Panel::Controls, Panel::Modal, Panel::Browser}) {
        if (panel == pinnedFront || distanceToHead.Of(panel) < 0.0f) {
            continue;
        }
        // Insertion sort on at most four panels: the strictly nearer ones move one slot towards the
        // front, so an equal one stays behind the panel inserted now.
        std::size_t slot = order.count;
        while (slot > 0 && distanceToHead.Of(order.backToFront[slot - 1]) < distanceToHead.Of(panel)) {
            order.backToFront[slot] = order.backToFront[slot - 1];
            --slot;
        }
        order.backToFront[slot] = panel;
        ++order.count;
    }
    if (pinnedFront != Panel::None && distanceToHead.Of(pinnedFront) >= 0.0f) {
        order.backToFront[order.count++] = pinnedFront;
    }
    return order;
}

// The panel the ray selects is the frontmost one it hits in the submitted order, so the panel seen
// under the cursor is the one that gets hover and clicks, even when the ray reaches a panel painted
// underneath at a smaller distance. `hitDistance` holds each panel's ray hit distance (t > 0).
inline Panel PickFrontmostPanel(const PanelLayerOrder &order, const PerPanel &hitDistance) {
    for (std::size_t i = order.count; i > 0; --i) {
        const Panel panel = order.backToFront[i - 1];
        if (hitDistance.Of(panel) > 0.0f) {
            return panel;
        }
    }
    return Panel::None;
}

} // namespace vrplayer
