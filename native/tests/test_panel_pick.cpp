#include "panel_pick.h"

#include <cassert>
#include <cstdint>
#include <iostream>

using namespace vrplayer;

static PerPanel Panels(float ui, float controls, float browser, float modal) {
    PerPanel p;
    p.ui = ui;
    p.controls = controls;
    p.browser = browser;
    p.modal = modal;
    return p;
}

static void TestOrderIsBackToFront() {
    // Default layout: controls ~1.38 m, Home 1.6 m, browser 2.2 m, docked Compact Stats 2.4 m.
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(1.6f, 1.38f, 2.2f, 2.4f));
    assert(order.count == 4);
    assert(order.backToFront[0] == Panel::Modal);
    assert(order.backToFront[1] == Panel::Browser);
    assert(order.backToFront[2] == Panel::Ui);
    assert(order.backToFront[3] == Panel::Controls);
    std::cout << "[PASS] TestOrderIsBackToFront\n";
}

static void TestAbsentPanelsAreLeftOut() {
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(1.6f, -1.0f, 2.2f, -1.0f));
    assert(order.count == 2);
    assert(order.backToFront[0] == Panel::Browser);
    assert(order.backToFront[1] == Panel::Ui);
    assert(OrderPanelsBackToFront(PerPanel{}).count == 0);
    std::cout << "[PASS] TestAbsentPanelsAreLeftOut\n";
}

static void TestTieDrawsBrowserInFront() {
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(2.0f, 2.0f, 2.0f, 2.0f));
    assert(order.count == 4);
    assert(order.backToFront[0] == Panel::Ui);
    assert(order.backToFront[1] == Panel::Controls);
    assert(order.backToFront[2] == Panel::Modal);
    assert(order.backToFront[3] == Panel::Browser);
    std::cout << "[PASS] TestTieDrawsBrowserInFront\n";
}

static void TestPinnedPanelIsDrawnLast() {
    // The centered modal (1.42 m) is farther than the controls (1.38 m) but owns the focus.
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(1.6f, 1.38f, -1.0f, 1.42f), Panel::Modal);
    assert(order.count == 3);
    assert(order.backToFront[2] == Panel::Modal);
    // A pinned panel that is not drawn is not added.
    assert(OrderPanelsBackToFront(Panels(1.6f, -1.0f, -1.0f, -1.0f), Panel::Modal).count == 1);
    std::cout << "[PASS] TestPinnedPanelIsDrawnLast\n";
}

static void TestHomeOverBrowserGetsTheClick() {
    // #298: Home (1.6 m) and browser (2.2 m) both drawn, the ray crosses both. The browser used to be
    // painted over the Home while the Home took the click; now the Home is painted in front and
    // takes the click.
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(1.6f, -1.0f, 2.2f, -1.0f));
    assert(order.backToFront[order.count - 1] == Panel::Ui);
    assert(PickFrontmostPanel(order, Panels(1.6f, -1.0f, 2.2f, -1.0f)) == Panel::Ui);
    std::cout << "[PASS] TestHomeOverBrowserGetsTheClick\n";
}

static void TestPickFollowsPaintNotHitDistance() {
    // A browser dragged and tilted next to the Home: its center (2.0 m) is behind the Home's
    // (1.6 m), so the Home is painted over it, but the ray reaches the browser first (t 1.5).
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(1.6f, -1.0f, 2.0f, -1.0f));
    assert(PickFrontmostPanel(order, Panels(1.7f, -1.0f, 1.5f, -1.0f)) == Panel::Ui);
    std::cout << "[PASS] TestPickFollowsPaintNotHitDistance\n";
}

static void TestNoHit() {
    const PanelLayerOrder order = OrderPanelsBackToFront(Panels(1.6f, 1.38f, 2.2f, 2.4f));
    assert(PickFrontmostPanel(order, PerPanel{}) == Panel::None);
    assert(PickFrontmostPanel(order, Panels(0.0f, 0.0f, 0.0f, 0.0f)) == Panel::None);
    // A panel hit but not drawn is not picked.
    assert(PickFrontmostPanel(OrderPanelsBackToFront(Panels(-1.0f, -1.0f, 2.2f, -1.0f)),
                              Panels(1.6f, -1.0f, -1.0f, -1.0f)) == Panel::None);
    std::cout << "[PASS] TestNoHit\n";
}

// Head-centered panels (cylinders around the head, quads facing it) are hit at their own depth. For
// any depths and any subset hit, the drawn order is back to front and the picked panel is the
// nearest hit one, the panel painted over the others where they overlap.
static void TestArbitraryDepthsStayConsistent() {
    uint32_t seed = 298u;
    auto next = [&seed]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    for (int round = 0; round < 20000; ++round) {
        PerPanel depth;
        PerPanel hit;
        float *depths[] = {&depth.ui, &depth.controls, &depth.browser, &depth.modal};
        float *hits[] = {&hit.ui, &hit.controls, &hit.browser, &hit.modal};
        for (int i = 0; i < 4; ++i) {
            const bool drawn = (next() % 4) != 0;
            // Quantized depths make ties common.
            *depths[i] = drawn ? 0.5f + 0.25f * static_cast<float>(next() % 12) : -1.0f;
            *hits[i] = (drawn && (next() % 2) != 0) ? *depths[i] : -1.0f;
        }
        const PanelLayerOrder order = OrderPanelsBackToFront(depth);
        for (std::size_t i = 1; i < order.count; ++i) {
            assert(depth.Of(order.backToFront[i - 1]) >= depth.Of(order.backToFront[i]));
        }
        const Panel picked = PickFrontmostPanel(order, hit);
        float nearest = -1.0f;
        for (Panel panel : {Panel::Ui, Panel::Controls, Panel::Modal, Panel::Browser}) {
            const float t = hit.Of(panel);
            if (t > 0.0f && (nearest < 0.0f || t < nearest)) {
                nearest = t;
            }
        }
        if (nearest < 0.0f) {
            assert(picked == Panel::None);
        } else {
            assert(hit.Of(picked) == nearest);
        }
    }
    std::cout << "[PASS] TestArbitraryDepthsStayConsistent\n";
}

int main() {
    TestOrderIsBackToFront();
    TestAbsentPanelsAreLeftOut();
    TestTieDrawsBrowserInFront();
    TestPinnedPanelIsDrawnLast();
    TestHomeOverBrowserGetsTheClick();
    TestPickFollowsPaintNotHitDistance();
    TestNoHit();
    TestArbitraryDepthsStayConsistent();
    return 0;
}
