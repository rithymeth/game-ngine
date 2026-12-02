#include "aether/ui/input.h"

#include "aether/ui/basic.h"
#include "aether/ui/controls.h"
#include "aether/ui/panels.h"

#include <algorithm>
#include <cmath>

namespace aether::ui {

namespace {

bool Shown(const Widget* w) {
    for (; w != nullptr; w = w->Parent()) {
        if (w->visibility == Visibility::Hidden || w->visibility == Visibility::Collapsed) return false;
    }
    return true;
}

// A layer laid out in the current safe area. The anchor comes from an
// already arranged owner, so only the popup itself is mirrored by Viewport.
class PopupLayer final : public Widget {
public:
    PopupLayer(const Viewport& viewport, Rect anchor) : viewport_(viewport), anchor_(anchor) { clip_children = true; }
    const char* TypeName() const override { return "PopupLayer"; }
    i32 MaxChildren() const override { return 1; }

protected:
    void ArrangeChildren(const LayoutContext& ctx) override {
        if (children_.empty()) return;
        Widget& child = *children_.front();
        const Rect safe = Geometry();
        const Vec2 desired = child.DesiredSize();
        const f32 top = std::clamp(anchor_.y, safe.y, safe.Bottom());
        const f32 bottom = std::clamp(anchor_.Bottom(), safe.y, safe.Bottom());
        const f32 above = top - safe.y;
        const f32 below = safe.Bottom() - bottom;
        const bool open_above = desired.y > below && above > below;
        const f32 width = std::min(desired.x, safe.w);
        f32 height = std::min(desired.y, open_above ? above : below);
        f32 y = open_above ? top - height : bottom;
        // If the owner fills most of the viewport, keep at least a useful
        // slice of the options by allowing it to be covered.
        if (height < std::min(desired.y, 32.0f)) {
            height = std::min(desired.y, safe.h);
            y = std::clamp(y, safe.y, safe.Bottom() - height);
        }
        const f32 authored_x = viewport_.direction == FlowDirection::RightToLeft
            ? safe.x + safe.Right() - anchor_.Right() : anchor_.x;
        const f32 x = std::clamp(authored_x, safe.x, safe.Right() - width);
        child.Arrange({x, y, width, height}, ctx);
    }

private:
    const Viewport& viewport_;
    Rect anchor_;
};

struct ScrollMove {
    ScrollBox* box;
    f32 offset;
};

bool IsWithin(const Widget* child, const Widget* ancestor) {
    for (; child != nullptr; child = child->Parent()) {
        if (child == ancestor) return true;
    }
    return false;
}

bool InView(const Widget* w) {
    Rect visible = w->Geometry();
    for (const Widget* p = w->Parent(); p != nullptr && !visible.Empty(); p = p->Parent()) {
        if (p->clip_children) visible = p->Geometry().Intersect(visible);
    }
    return !visible.Empty();
}

// Project the surviving part through each clip from the inside out. A scroll
// can move its contents, but it cannot restore pixels removed by an inner clip.
bool RevealPath(Widget* w, std::vector<ScrollMove>* moves = nullptr,
                const Widget* from = nullptr, NavDirection dir = NavDirection::Next) {
    Rect visible = w->Geometry();
    for (Widget* p = w->Parent(); p != nullptr && !visible.Empty(); p = p->Parent()) {
        if (auto* scroll = dynamic_cast<ScrollBox*>(p)) {
            if (from != nullptr && p->clip_children && visible.Intersect(p->Geometry()).Empty()) {
                // Automatic arrow/D-pad navigation may only reach a hidden
                // row in the scroller it is already navigating, along its axis.
                const bool horizontal = dir == NavDirection::Left || dir == NavDirection::Right;
                if (horizontal != scroll->horizontal || !IsWithin(from, p)) return false;
            }
            const f32 offset = scroll->OffsetToReveal(visible);
            const f32 delta = scroll->Offset() - offset;
            if (delta != 0.0f) {
                if (scroll->horizontal) visible.x += delta;
                else visible.y += delta;
                if (moves != nullptr) moves->push_back({scroll, offset});
            }
        }
        if (p->clip_children) visible = p->Geometry().Intersect(visible);
    }
    return !visible.Empty();
}

void Collect(Widget* w, std::vector<Widget*>& out) {
    if (w->Focusable() && w->IsEnabled() && Shown(w) && (InView(w) || RevealPath(w))) out.push_back(w);
    for (usize i = 0; i < w->ChildCount(); ++i) Collect(w->Child(i), out);
}

bool Contains(const Widget* root, const Widget* w) {
    if (root == w) return true;
    for (usize i = 0; i < root->ChildCount(); ++i) {
        if (Contains(root->Child(i), w)) return true;
    }
    return false;
}

Vec2 Center(const Rect& r) { return {r.x + r.w * 0.5f, r.y + r.h * 0.5f}; }

// Scoped "handler is running" marker: popups closed inside handlers wait until it ends.
struct Dispatch {
    int& depth;
    explicit Dispatch(int& d) : depth(d) { ++depth; }
    ~Dispatch() { --depth; }
};

} // namespace

Vec2 UIInputRouter::ToLayout(Vec2 pixel) const {
    const f32 k = viewport_.Scale();
    return {pixel.x / k, pixel.y / k};
}

bool UIInputRouter::Within(const Widget* w, const Widget* root) {
    return IsWithin(w, root);
}

bool UIInputRouter::Alive(const Widget* w) const {
    if (w == nullptr) return false;
    for (usize i = 0; i < viewport_.LayerCount(); ++i) {
        if (Contains(viewport_.Layer(i), w)) return true;
    }
    return false;
}

u64 UIInputRouter::InputBinding(const Widget* w) {
    // The newest binding in the ancestry covers nested virtual rows as
    // well as controls that only inherit their row's identity.
    u64 binding = 0;
    for (; w != nullptr; w = w->Parent()) binding = std::max(binding, w->input_binding_);
    return binding;
}

void UIInputRouter::Sanitize() {
    const bool popup_alive = Alive(popup_);
    if (popup_ != nullptr && (!popup_alive ||
        (popup_owner_ != nullptr && (!Alive(popup_owner_) || !Shown(popup_owner_))))) {
        // A popup lives in a separate layer, so it doesn't inherit the
        // owner's visibility. Make it inert even during deferred close.
        if (popup_alive) popup_->visibility = Visibility::Collapsed;
        ClosePopup();
    }
    if (!Alive(hovered_)) hovered_ = nullptr;
    else if (!Shown(hovered_) || InputBinding(hovered_) != hovered_binding_) {
        hovered_->hovered_ = false;
        hovered_ = nullptr;
    }
    if (!Alive(focused_)) focused_ = nullptr;
    else if (!Shown(focused_) || InputBinding(focused_) != focused_binding_) {
        focused_->focused_ = false;
        focused_ = nullptr;
    }
    for (auto it = captured_.begin(); it != captured_.end();) {
        Widget* widget = it->second.widget;
        if (!Alive(widget)) it = captured_.erase(it);
        else if (!Shown(widget) || InputBinding(widget) != it->second.binding) {
            it = captured_.erase(it);
            widget->OnPointerCaptureLost();
        } else ++it;
    }
    if (!Alive(tooltip_)) tooltip_ = nullptr, tooltip_text_.clear();
    if (tooltip_source_ != nullptr && (!Alive(tooltip_source_) || !Shown(tooltip_source_))) {
        tooltip_source_ = nullptr;
        HideTooltip();
    }
}

Widget* UIInputRouter::InteractiveOf(Widget* w) {
    for (; w != nullptr; w = w->Parent()) {
        if (w->Interactive()) return w;
    }
    return nullptr;
}

Widget* UIInputRouter::Captured(u32 pointer) const {
    const auto it = captured_.find(pointer);
    return it == captured_.end() ? nullptr : it->second.widget;
}

void UIInputRouter::SetHovered(Widget* w) {
    if (w == hovered_) return;
    if (hovered_ != nullptr) {
        hovered_->hovered_ = false;
        hovered_->OnHover(false);
    }
    hovered_ = w;
    hovered_binding_ = InputBinding(w);
    if (hovered_ != nullptr) {
        hovered_->hovered_ = true;
        hovered_->OnHover(true);
    }
}

void UIInputRouter::SetFocus(Widget* w) {
    Sanitize();
    if (w != nullptr && (!Alive(w) || !Shown(w))) return;
    if (w == focused_) return;
    if (focused_ != nullptr) {
        focused_->focused_ = false;
        focused_->OnFocus(false);
    }
    focused_ = w;
    focused_binding_ = InputBinding(w);
    if (focused_ == nullptr) return;
    focused_->focused_ = true;
    focused_->OnFocus(true);
    // Use the same projection as navigation so nested scroll boxes
    // reveal the target together, with only one layout pass.
    std::vector<ScrollMove> moves;
    if (RevealPath(focused_, &moves)) {
        for (const auto& move : moves) move.box->ScrollTo(move.offset);
    }
    Relayout();
}

void UIInputRouter::Finish() {
    if (dispatching_ > 0) return;
    if (close_popup_) {
        close_popup_ = false;
        ClosePopup();
    }
}

bool UIInputRouter::PointerMove(Vec2 pixel, u32 pointer) {
    Sanitize();
    const Vec2 p = ToLayout(pixel);
    Widget* hit = viewport_.HitTest(pixel);
    if (pointer == 0) {
        pointer_ = p;
        if (Widget* c = Captured(0)) SetHovered(Within(hit, c) ? c : nullptr); // a held control stays "pressed" only while over it
        else SetHovered(InteractiveOf(hit));
        // A tooltip's source: the nearest widget with one.
        Widget* source = hit;
        while (source != nullptr && source->tooltip.empty()) source = source->Parent();
        if (source != tooltip_source_) {
            HideTooltip();
            tooltip_source_ = source;
            hover_time_ = 0.0f;
        }
    }
    bool used = hit != nullptr;
    if (Widget* c = Captured(pointer)) {
        Dispatch d(dispatching_);
        c->OnPointerMove({p, 0, pointer}, *this);
        used = true;
    }
    Finish();
    return used;
}

bool UIInputRouter::PointerDown(Vec2 pixel, int button, u32 pointer) {
    Sanitize();
    HideTooltip();
    tooltip_source_ = nullptr;
    const Vec2 p = ToLayout(pixel);
    Widget* hit = viewport_.HitTest(pixel);
    if (popup_ != nullptr && Shown(popup_) && !Within(hit, popup_)) {
        // A click outside a popup only closes it.
        Widget* owner = popup_owner_;
        ClosePopup();
        if (owner != nullptr) SetFocus(owner);
        return true;
    }
    Widget* target = InteractiveOf(hit);
    if (target != nullptr && target->IsEnabled()) {
        const u64 binding = InputBinding(target);
        if (target->Focusable()) SetFocus(target);
        if (Alive(target) && Shown(target) && InputBinding(target) == binding) {
            Dispatch d(dispatching_);
            if (target->OnPointerDown({p, button, pointer}, *this)) captured_[pointer] = {target, binding};
        }
    }
    Finish();
    return hit != nullptr;
}

bool UIInputRouter::PointerUp(Vec2 pixel, int button, u32 pointer) {
    Sanitize();
    const Vec2 p = ToLayout(pixel);
    Widget* hit = viewport_.HitTest(pixel);
    Widget* c = Captured(pointer);
    if (c == nullptr) return hit != nullptr;
    captured_.erase(pointer);
    {
        Dispatch d(dispatching_);
        c->OnPointerUp({p, button, pointer}, Within(hit, c), *this);
    }
    Finish();
    Sanitize();
    if (pointer == 0) SetHovered(InteractiveOf(viewport_.HitTest(pixel)));
    return true;
}

void UIInputRouter::CancelPointer(Vec2 pixel, u32 pointer) {
    Sanitize();
    if (Widget* c = Captured(pointer)) {
        captured_.erase(pointer);
        Dispatch d(dispatching_);
        c->OnPointerUp({ToLayout(pixel), 0, pointer}, false, *this);
    }
    Finish();
    Sanitize();
    if (pointer == 0) {
        SetHovered(nullptr);
        tooltip_source_ = nullptr;
        hover_time_ = 0.0f;
        HideTooltip();
    }
}

bool UIInputRouter::Wheel(Vec2 pixel, f32 delta) {
    Sanitize();
    Widget* hit = viewport_.HitTest(pixel);
    bool handled = false;
    {
        Dispatch d(dispatching_);
        for (Widget* w = hit; w != nullptr; w = w->Parent()) {
            if (w->IsEnabled() && w->OnWheel(delta, *this)) {
                handled = true;
                break;
            }
        }
    }
    Relayout(); // scroll offsets apply on layout
    Sanitize(); // a virtual row may now represent another item
    Finish();
    return handled;
}

std::vector<Widget*> UIInputRouter::Candidates() const {
    std::vector<Widget*> out;
    if (popup_ != nullptr && Shown(popup_)) {
        Collect(popup_, out);
        return out;
    }
    for (usize i = 0; i < viewport_.LayerCount(); ++i) {
        Widget* layer = viewport_.Layer(i);
        if (layer != tooltip_) Collect(layer, out);
    }
    return out;
}

Widget* UIInputRouter::NavigationTarget(Widget* from, NavDirection dir) const {
    const std::vector<Widget*> all = Candidates();
    if (all.empty()) return nullptr;
    if (from == nullptr) {
        if (dir == NavDirection::Previous) return all.back();
        if (dir == NavDirection::Next) return all.front();
        const auto visible = std::find_if(all.begin(), all.end(), InView);
        return visible == all.end() ? nullptr : *visible;
    }
    // An explicit target by name wins.
    const std::string* named = nullptr;
    switch (dir) {
    case NavDirection::Up: named = &from->navigation.up; break;
    case NavDirection::Down: named = &from->navigation.down; break;
    case NavDirection::Left: named = &from->navigation.left; break;
    case NavDirection::Right: named = &from->navigation.right; break;
    default: break;
    }
    if (named != nullptr && !named->empty()) {
        for (Widget* w : all) {
            if (w->name == *named) return w;
        }
    }
    if (dir == NavDirection::Next || dir == NavDirection::Previous) {
        // Tree order, wrapping round.
        const auto it = std::find(all.begin(), all.end(), from);
        if (it == all.end()) return all.front();
        const usize i = static_cast<usize>(it - all.begin());
        return dir == NavDirection::Next ? all[(i + 1) % all.size()] : all[(i + all.size() - 1) % all.size()];
    }
    // Spatially: the nearest whose centre lies that way, favouring ones in line.
    const Vec2 c0 = Center(from->Geometry());
    Widget* best = nullptr;
    f32 best_score = 1e30f;
    for (Widget* w : all) {
        if (w == from || (!InView(w) && !RevealPath(w, nullptr, from, dir))) continue;
        const Vec2 d = Center(w->Geometry()) - c0;
        f32 along = 0.0f, across = 0.0f;
        switch (dir) {
        case NavDirection::Up: along = -d.y, across = d.x; break;
        case NavDirection::Down: along = d.y, across = d.x; break;
        case NavDirection::Left: along = -d.x, across = d.y; break;
        case NavDirection::Right: along = d.x, across = d.y; break;
        default: break;
        }
        if (along <= 0.5f) continue;
        const f32 score = along + 2.0f * std::fabs(across);
        if (score < best_score) best_score = score, best = w;
    }
    return best;
}

bool UIInputRouter::Navigate(NavDirection dir) {
    Sanitize();
    HideTooltip();
    if (focused_ != nullptr) {
        bool used;
        {
            Dispatch d(dispatching_);
            used = focused_->IsEnabled() && focused_->OnNavigate(dir, *this);
        }
        Finish();
        if (used) return true;
    }
    Widget* next = NavigationTarget(focused_, dir);
    if (next == nullptr) return focused_ != nullptr;
    SetFocus(next);
    return true;
}

bool UIInputRouter::Accept() {
    Sanitize();
    if (focused_ == nullptr || !focused_->IsEnabled()) return false;
    bool used;
    {
        Dispatch d(dispatching_);
        used = focused_->OnAccept(*this);
    }
    Finish();
    return used;
}

bool UIInputRouter::Cancel() {
    Sanitize();
    if (popup_ != nullptr && Shown(popup_)) {
        Widget* owner = popup_owner_;
        ClosePopup();
        if (owner != nullptr) SetFocus(owner);
        return true;
    }
    bool used = false;
    {
        Dispatch d(dispatching_);
        for (Widget* w = focused_; w != nullptr && !used; w = w->Parent()) used = w->OnCancel(*this);
    }
    Finish();
    return used;
}

bool UIInputRouter::Text(std::string_view utf8) {
    Sanitize();
    if (focused_ == nullptr || !focused_->WantsText() || !focused_->IsEnabled()) return false;
    bool used;
    {
        Dispatch d(dispatching_);
        used = focused_->OnText(utf8, *this);
        Relayout();
    }
    Finish();
    return used;
}

bool UIInputRouter::Key(EditKey key, bool shift) {
    Sanitize();
    if (focused_ == nullptr || !focused_->WantsText() || !focused_->IsEnabled()) return false;
    bool used;
    {
        Dispatch d(dispatching_);
        used = focused_->OnKey(key, shift, *this);
        Relayout();
    }
    Finish();
    return used;
}

Widget* UIInputRouter::OpenPopup(std::unique_ptr<Widget> content, const Rect& below, Widget* owner) {
    if (popup_ != nullptr) {
        viewport_.Remove(popup_);
        popup_ = nullptr;
    }
    auto root = std::make_unique<PopupLayer>(viewport_, below);
    root->name = "__popup";
    Widget* inner = root->AddChild(std::move(content));
    popup_ = viewport_.Add(std::move(root), kPopupZ);
    popup_owner_ = owner;
    Relayout();
    return inner;
}

void UIInputRouter::ClosePopup() {
    if (dispatching_ > 0) {
        close_popup_ = true;
        return;
    }
    if (popup_ == nullptr) return;
    if (Alive(popup_owner_)) {
        if (auto* dd = dynamic_cast<Dropdown*>(popup_owner_)) dd->open_ = false;
    }
    Widget* doomed = popup_;
    popup_ = nullptr;
    popup_owner_ = nullptr;
    viewport_.Remove(doomed); // destroyed here
    Sanitize();
    Relayout();
}

void UIInputRouter::HideTooltip() {
    if (tooltip_ != nullptr) {
        viewport_.Remove(tooltip_);
        tooltip_ = nullptr;
        tooltip_text_.clear();
    }
    hover_time_ = 0.0f;
}

void UIInputRouter::Tick(f32 dt) {
    Sanitize();
    if (tooltip_source_ == nullptr || tooltip_ != nullptr || Captured(0) != nullptr) return; // not while dragging
    hover_time_ += dt;
    if (hover_time_ < tooltip_delay) return;
    auto root = std::make_unique<Canvas>();
    root->name = "__tooltip";
    root->visibility = Visibility::HitTestInvisible;
    auto* box = root->Add<Border>();
    box->background = Brush::Solid({0.08f, 0.08f, 0.1f, 0.95f});
    box->padding = {8, 4, 8, 4};
    box->slot.auto_size = true;
    const Rect safe = viewport_.SafeRect();
    box->slot.position = {pointer_.x + 16.0f - safe.x, pointer_.y + 20.0f - safe.y};
    auto* label = box->Add<ui::Text>(tooltip_source_->tooltip);
    label->size = 16.0f;
    tooltip_text_ = tooltip_source_->tooltip;
    tooltip_ = viewport_.Add(std::move(root), kTooltipZ);
    Relayout();
}

// --- The bridge from device state ---------------------------------------------------------------------

bool UIInputBridge::Fire(Pad pad, bool down, f32 dt, bool repeats) {
    if (!down) {
        held_[pad] = false;
        return false;
    }
    if (!held_[pad]) {
        held_[pad] = true;
        timer_[pad] = repeat_delay;
        return true;
    }
    if (!repeats) return false;
    timer_[pad] -= dt;
    if (timer_[pad] > 0.0f) return false;
    timer_[pad] += repeat_interval;
    return true;
}

void UIInputBridge::ReplayOrderedKey(input::Key key, bool down, bool shift) {
    if (key == input::Key::Enter) {
        // Enter and the snapshot accept controls share a non-repeating
        // latch. The following snapshot must not accept this press twice.
        if (down) {
            if (Fire(Accept, true, 0.0f, false)) router_.Accept();
        } else if (!other_accept_down_) {
            held_[Accept] = false;
        }
    } else if (key == input::Key::Tab) {
        if (Fire(Tab, down, 0.0f, false)) router_.Navigate(shift ? NavDirection::Previous : NavDirection::Next);
    } else if (key == input::Key::Backspace) {
        if (Fire(Backspace, down, 0.0f, false)) router_.Key(EditKey::Backspace);
    } else if (key == input::Key::Delete) {
        if (Fire(Delete, down, 0.0f, false)) router_.Key(EditKey::Delete);
    }
}

void UIInputBridge::CancelOrderedKeys() {
    held_[Accept] = false;
    other_accept_down_ = false;
    held_[Tab] = false;
    ReplayOrderedKey(input::Key::Backspace, false);
    ReplayOrderedKey(input::Key::Delete, false);
}

void UIInputBridge::Update(const input::InputState& s, f32 dt) { Update(s, dt, false); }

void UIInputBridge::Update(const input::InputState& s, f32 dt, bool key_edges_replayed) {
    using input::Key;
    const auto replayed = [&](Key key) {
        if (!key_edges_replayed) return false;
        for (const auto& sample : s.TextSamples()) if (sample.key == key) return true;
        return false;
    };
    const bool shift = s.IsDown(Key::LeftShift) || s.IsDown(Key::RightShift);
    const bool ctrl = s.IsDown(Key::LeftCtrl) || s.IsDown(Key::RightCtrl);
    const Widget* focused = router_.Focused();
    const bool typing = focused != nullptr && focused->WantsText();
    const f32 sx = s.Value(Key::GamepadLeftStickX), sy = s.Value(Key::GamepadLeftStickY);
    // In a text box the arrow keys move the cursor; the d-pad and stick still navigate.
    const bool up = s.IsDown(Key::Up) || s.IsDown(Key::GamepadDPadUp) || sy > stick_threshold;
    const bool down = s.IsDown(Key::Down) || s.IsDown(Key::GamepadDPadDown) || sy < -stick_threshold;
    const bool left = (!typing && s.IsDown(Key::Left)) || s.IsDown(Key::GamepadDPadLeft) || sx < -stick_threshold;
    const bool right = (!typing && s.IsDown(Key::Right)) || s.IsDown(Key::GamepadDPadRight) || sx > stick_threshold;
    if (Fire(Up, up, dt, true)) router_.Navigate(NavDirection::Up);
    if (Fire(Down, down, dt, true)) router_.Navigate(NavDirection::Down);
    if (Fire(Left, left, dt, true)) router_.Navigate(NavDirection::Left);
    if (Fire(Right, right, dt, true)) router_.Navigate(NavDirection::Right);
    if (!replayed(Key::Tab) && Fire(Tab, s.IsDown(Key::Tab), dt, true)) router_.Navigate(shift ? NavDirection::Previous : NavDirection::Next);
    other_accept_down_ = s.IsDown(Key::GamepadA) || (!typing && s.IsDown(Key::Space));
    if (Fire(Accept, s.IsDown(Key::Enter) || other_accept_down_, dt, false)) router_.Accept();
    if (Fire(Cancel, s.IsDown(Key::Escape) || s.IsDown(Key::GamepadB), dt, false)) router_.Cancel();
    if (!replayed(Key::Backspace) && Fire(Backspace, typing && s.IsDown(Key::Backspace), dt, true)) router_.Key(EditKey::Backspace, shift);
    if (!replayed(Key::Delete) && Fire(Delete, typing && s.IsDown(Key::Delete), dt, true)) router_.Key(EditKey::Delete, shift);
    if (Fire(EditLeft, typing && s.IsDown(Key::Left), dt, true)) router_.Key(EditKey::Left, shift);
    if (Fire(EditRight, typing && s.IsDown(Key::Right), dt, true)) router_.Key(EditKey::Right, shift);
    if (Fire(Home, typing && s.IsDown(Key::Home), dt, false)) router_.Key(EditKey::Home, shift);
    if (Fire(End, typing && s.IsDown(Key::End), dt, false)) router_.Key(EditKey::End, shift);
    if (Fire(SelectAll, typing && ctrl && s.IsDown(Key::A), dt, false)) router_.Key(EditKey::SelectAll, false);
}

void UIInputBridge::SetModal(input::InputSystem& system, bool modal, i32 priority) {
    if (!modal) {
        system.RemoveContext(kModalContext);
        return;
    }
    input::InputMappingContext context;
    context.name = kModalContext;
    context.block_lower_contexts = true;
    system.AddContext(std::move(context), priority);
}

} // namespace aether::ui
