#pragma once

#include "aether/core/base.h"
#include "aether/reflection/reflection.h"

#include <array>
#include <span>
#include <vector>

namespace aether::input {

// Every input the engine knows, across devices (Phase 10). Buttons have a
// value of 0 or 1; axes (mouse movement and wheel, sticks, triggers) are
// analog. Saved by name ("W", "GamepadA", "MouseX"), so the numbering may
// change.
enum class Key : u16 {
    None,
    A,
    B,
    C,
    D,
    E,
    F,
    G,
    H,
    I,
    J,
    K,
    L,
    M,
    N,
    O,
    P,
    Q,
    R,
    S,
    T,
    U,
    V,
    W,
    X,
    Y,
    Z,
    Num0,
    Num1,
    Num2,
    Num3,
    Num4,
    Num5,
    Num6,
    Num7,
    Num8,
    Num9,
    Space,
    Enter,
    Escape,
    Tab,
    Backspace,
    Delete,
    Insert,
    Home,
    End,
    PageUp,
    PageDown,
    LeftShift,
    RightShift,
    LeftCtrl,
    RightCtrl,
    LeftAlt,
    RightAlt,
    Up,
    Down,
    Left,
    Right,
    Minus,
    Equals,
    LeftBracket,
    RightBracket,
    Semicolon,
    Apostrophe,
    Comma,
    Period,
    Slash,
    Backslash,
    Grave,
    F1,
    F2,
    F3,
    F4,
    F5,
    F6,
    F7,
    F8,
    F9,
    F10,
    F11,
    F12,
    MouseLeft,
    MouseRight,
    MouseMiddle,
    MouseButton4,
    MouseButton5,
    MouseX,
    MouseY,
    MouseWheel,
    GamepadA,
    GamepadB,
    GamepadX,
    GamepadY,
    GamepadLeftShoulder,
    GamepadRightShoulder,
    GamepadBack,
    GamepadStart,
    GamepadLeftThumb,
    GamepadRightThumb,
    GamepadDPadUp,
    GamepadDPadDown,
    GamepadDPadLeft,
    GamepadDPadRight,
    GamepadLeftStickX,
    GamepadLeftStickY,
    GamepadRightStickX,
    GamepadRightStickY,
    GamepadLeftTrigger,
    GamepadRightTrigger,
    LeftSuper,
    RightSuper,
    Count
};

inline constexpr usize kKeyCount = static_cast<usize>(Key::Count);

// Mouse movement/wheel (per-frame deltas), sticks (-1..1) and triggers (0..1).
constexpr bool IsAxis(Key key) {
    return key == Key::MouseX || key == Key::MouseY || key == Key::MouseWheel ||
           (key >= Key::GamepadLeftStickX && key <= Key::GamepadRightTrigger);
}
// Values that are per-frame deltas, reset by InputState::EndFrame.
constexpr bool IsDelta(Key key) { return key == Key::MouseX || key == Key::MouseY || key == Key::MouseWheel; }

const char* KeyName(Key key);
Key KeyFromName(std::string_view name); // Key::None if unknown

// The raw device layer: what each key is doing right now, fed by the
// platform (window messages, XInput) or by tests with synthetic events.
class InputState {
public:
    void SetButton(Key key, bool down) { SetAxis(key, down ? 1.0f : 0.0f); }
    void SetAxis(Key key, f32 value) {
        values_[Index(key)] = value;
        if (key == Key::MouseWheel) {
            wheel_samples_.clear();
            wheel_without_position_ = value;
        }
    }
    // Mouse movement and wheel accumulate over the frame.
    void AddMouseDelta(f32 dx, f32 dy) {
        values_[Index(Key::MouseX)] += dx;
        values_[Index(Key::MouseY)] += dy;
    }
    // Keep each wheel delta at the cursor's position and its order relative
    // to pointer transitions, while exposing the sum as a gameplay axis.
    struct WheelSample {
        f32 x, y, delta;
        usize preceding_pointers = 0;
        usize order = 0;
    };
    void AddWheel(f32 delta) {
        if (delta == 0.0f) return;
        values_[Index(Key::MouseWheel)] += delta;
        const auto& mouse = pointers_[0];
        if (mouse.active) wheel_samples_.push_back({mouse.x, mouse.y, delta, pointer_samples_.size(), sample_order_++});
        else wheel_without_position_ += delta;
    }
    std::span<const WheelSample> WheelSamples() const { return wheel_samples_; }
    f32 WheelWithoutPosition() const { return wheel_without_position_; }

    // Committed printable Unicode or an ordered UI edit, accept, or Tab edge.
    // Other keyboard controls remain device snapshots.
    struct TextSample {
        u32 codepoint;
        usize preceding_pointers, order;
        Key key = Key::None;
        bool down = false;
        bool shift = false; // sampled at the key edge, not at frame end
    };
    void AddTextSample(u32 codepoint) {
        if (codepoint < 0x20 || codepoint == 0x7F || (codepoint >= 0xD800 && codepoint <= 0xDFFF) || codepoint > 0x10FFFF) return;
        text_samples_.push_back({codepoint, pointer_samples_.size(), sample_order_++});
    }
    void AddTextKeyTransition(Key key, bool down) {
        if ((key != Key::Backspace && key != Key::Delete && key != Key::Enter && key != Key::Tab) || IsDown(key) == down) return;
        const bool shift = IsDown(Key::LeftShift) || IsDown(Key::RightShift);
        text_samples_.push_back({0, pointer_samples_.size(), sample_order_++, key, down, shift});
    }
    std::span<const TextSample> TextSamples() const { return text_samples_; }

    f32 Value(Key key) const { return values_[Index(key)]; }
    bool IsDown(Key key) const { return values_[Index(key)] >= 0.5f; }

    // After frame input has been processed: resets deltas and ordered samples.
    void EndFrame() {
        for (Key key : {Key::MouseX, Key::MouseY, Key::MouseWheel}) {
            SetAxis(key, 0.0f);
        }
        pointer_samples_.clear();
        text_samples_.clear();
        sample_order_ = 0;
    }
    // Everything released and centred (e.g. the window lost focus).
    void Clear() {
        values_.fill(0.0f);
        pointers_ = {};
        touch_ids_ = {};
        pointer_samples_.clear();
        text_samples_.clear();
        sample_order_ = 0;
        wheel_samples_.clear();
        wheel_without_position_ = 0.0f;
        ++clear_generation_;
    }
    // Lets consumers distinguish a device reset from an ordinary release,
    // even when new input arrives before the next update.
    u64 ClearGeneration() const { return clear_generation_; }

    // --- Pointers ------------------------------------------------------------------------
    // Where the pointers are, in window pixels: the mouse is pointer 0 (always there; `down` follows its left button), and each touch takes
    // the next free slot, 1 .. kMaxPointers - 1, until it ends. The first touch also holds Key::MouseLeft, so code written for the mouse
    // works on a phone. UIInputRouter and the player's UI take these; gameplay can read them too.
    struct Pointer {
        f32 x = 0.0f, y = 0.0f;
        bool down = false;   // a button or a finger is pressed
        bool active = false; // the mouse (always) or a finger on the screen
    };
    static constexpr usize kMaxPointers = 10;
    const Pointer& GetPointer(usize index) const { return pointers_[index < kMaxPointers ? index : 0]; }
    void SetPointer(usize index, f32 x, f32 y, bool down, bool active) {
        if (index < kMaxPointers) pointers_[index] = {x, y, down, active};
    }
    // A platform event also records changes in arrival order so a complete
    // click, drag, or tap between two ticks does not collapse to a snapshot.
    struct PointerSample { usize index; Pointer pointer; };
    void AddPointerSample(usize index, f32 x, f32 y, bool down, bool active) {
        if (index >= kMaxPointers) return;
        const Pointer& before = pointers_[index];
        if (before.x == x && before.y == y && before.down == down && before.active == active) return;
        SetPointer(index, x, y, down, active);
        pointer_samples_.push_back({index, pointers_[index]});
    }
    std::span<const PointerSample> PointerSamples() const { return pointer_samples_; }
    // The slot (1 ..) a touch id uses: its own if it has one, else (with `create`) the lowest free one; -1 if none is free or it has none.
    i32 TouchSlot(u32 touch_id, bool create) {
        for (usize i = 1; i < kMaxPointers; ++i) {
            if (touch_ids_[i].used && touch_ids_[i].id == touch_id) return static_cast<i32>(i);
        }
        if (!create) return -1;
        for (usize i = 1; i < kMaxPointers; ++i) {
            if (!touch_ids_[i].used) {
                touch_ids_[i] = {true, touch_id};
                return static_cast<i32>(i);
            }
        }
        return -1;
    }
    void ReleaseTouchSlot(u32 touch_id) {
        for (usize i = 1; i < kMaxPointers; ++i) {
            if (touch_ids_[i].used && touch_ids_[i].id == touch_id) touch_ids_[i] = {};
        }
    }

private:
    struct TouchId {
        bool used = false;
        u32 id = 0;
    };
    static usize Index(Key key) {
        const usize i = static_cast<usize>(key);
        return i < kKeyCount ? i : 0;
    }
    std::array<f32, kKeyCount> values_{};
    std::array<Pointer, kMaxPointers> pointers_{};
    std::array<TouchId, kMaxPointers> touch_ids_{};
    std::vector<PointerSample> pointer_samples_;
    std::vector<TextSample> text_samples_;
    usize sample_order_ = 0;
    u64 clear_generation_ = 0;
    std::vector<WheelSample> wheel_samples_;
    f32 wheel_without_position_ = 0.0f;
};

} // namespace aether::input

AETHER_ENUM(aether::input::Key, 1,
    AETHER_ENUM_VALUE(None),
    AETHER_ENUM_VALUE(A),
    AETHER_ENUM_VALUE(B),
    AETHER_ENUM_VALUE(C),
    AETHER_ENUM_VALUE(D),
    AETHER_ENUM_VALUE(E),
    AETHER_ENUM_VALUE(F),
    AETHER_ENUM_VALUE(G),
    AETHER_ENUM_VALUE(H),
    AETHER_ENUM_VALUE(I),
    AETHER_ENUM_VALUE(J),
    AETHER_ENUM_VALUE(K),
    AETHER_ENUM_VALUE(L),
    AETHER_ENUM_VALUE(M),
    AETHER_ENUM_VALUE(N),
    AETHER_ENUM_VALUE(O),
    AETHER_ENUM_VALUE(P),
    AETHER_ENUM_VALUE(Q),
    AETHER_ENUM_VALUE(R),
    AETHER_ENUM_VALUE(S),
    AETHER_ENUM_VALUE(T),
    AETHER_ENUM_VALUE(U),
    AETHER_ENUM_VALUE(V),
    AETHER_ENUM_VALUE(W),
    AETHER_ENUM_VALUE(X),
    AETHER_ENUM_VALUE(Y),
    AETHER_ENUM_VALUE(Z),
    AETHER_ENUM_VALUE(Num0),
    AETHER_ENUM_VALUE(Num1),
    AETHER_ENUM_VALUE(Num2),
    AETHER_ENUM_VALUE(Num3),
    AETHER_ENUM_VALUE(Num4),
    AETHER_ENUM_VALUE(Num5),
    AETHER_ENUM_VALUE(Num6),
    AETHER_ENUM_VALUE(Num7),
    AETHER_ENUM_VALUE(Num8),
    AETHER_ENUM_VALUE(Num9),
    AETHER_ENUM_VALUE(Space),
    AETHER_ENUM_VALUE(Enter),
    AETHER_ENUM_VALUE(Escape),
    AETHER_ENUM_VALUE(Tab),
    AETHER_ENUM_VALUE(Backspace),
    AETHER_ENUM_VALUE(Delete),
    AETHER_ENUM_VALUE(Insert),
    AETHER_ENUM_VALUE(Home),
    AETHER_ENUM_VALUE(End),
    AETHER_ENUM_VALUE(PageUp),
    AETHER_ENUM_VALUE(PageDown),
    AETHER_ENUM_VALUE(LeftShift),
    AETHER_ENUM_VALUE(RightShift),
    AETHER_ENUM_VALUE(LeftCtrl),
    AETHER_ENUM_VALUE(RightCtrl),
    AETHER_ENUM_VALUE(LeftAlt),
    AETHER_ENUM_VALUE(RightAlt),
    AETHER_ENUM_VALUE(Up),
    AETHER_ENUM_VALUE(Down),
    AETHER_ENUM_VALUE(Left),
    AETHER_ENUM_VALUE(Right),
    AETHER_ENUM_VALUE(Minus),
    AETHER_ENUM_VALUE(Equals),
    AETHER_ENUM_VALUE(LeftBracket),
    AETHER_ENUM_VALUE(RightBracket),
    AETHER_ENUM_VALUE(Semicolon),
    AETHER_ENUM_VALUE(Apostrophe),
    AETHER_ENUM_VALUE(Comma),
    AETHER_ENUM_VALUE(Period),
    AETHER_ENUM_VALUE(Slash),
    AETHER_ENUM_VALUE(Backslash),
    AETHER_ENUM_VALUE(Grave),
    AETHER_ENUM_VALUE(F1),
    AETHER_ENUM_VALUE(F2),
    AETHER_ENUM_VALUE(F3),
    AETHER_ENUM_VALUE(F4),
    AETHER_ENUM_VALUE(F5),
    AETHER_ENUM_VALUE(F6),
    AETHER_ENUM_VALUE(F7),
    AETHER_ENUM_VALUE(F8),
    AETHER_ENUM_VALUE(F9),
    AETHER_ENUM_VALUE(F10),
    AETHER_ENUM_VALUE(F11),
    AETHER_ENUM_VALUE(F12),
    AETHER_ENUM_VALUE(MouseLeft),
    AETHER_ENUM_VALUE(MouseRight),
    AETHER_ENUM_VALUE(MouseMiddle),
    AETHER_ENUM_VALUE(MouseButton4),
    AETHER_ENUM_VALUE(MouseButton5),
    AETHER_ENUM_VALUE(MouseX),
    AETHER_ENUM_VALUE(MouseY),
    AETHER_ENUM_VALUE(MouseWheel),
    AETHER_ENUM_VALUE(GamepadA),
    AETHER_ENUM_VALUE(GamepadB),
    AETHER_ENUM_VALUE(GamepadX),
    AETHER_ENUM_VALUE(GamepadY),
    AETHER_ENUM_VALUE(GamepadLeftShoulder),
    AETHER_ENUM_VALUE(GamepadRightShoulder),
    AETHER_ENUM_VALUE(GamepadBack),
    AETHER_ENUM_VALUE(GamepadStart),
    AETHER_ENUM_VALUE(GamepadLeftThumb),
    AETHER_ENUM_VALUE(GamepadRightThumb),
    AETHER_ENUM_VALUE(GamepadDPadUp),
    AETHER_ENUM_VALUE(GamepadDPadDown),
    AETHER_ENUM_VALUE(GamepadDPadLeft),
    AETHER_ENUM_VALUE(GamepadDPadRight),
    AETHER_ENUM_VALUE(GamepadLeftStickX),
    AETHER_ENUM_VALUE(GamepadLeftStickY),
    AETHER_ENUM_VALUE(GamepadRightStickX),
    AETHER_ENUM_VALUE(GamepadRightStickY),
    AETHER_ENUM_VALUE(GamepadLeftTrigger),
    AETHER_ENUM_VALUE(GamepadRightTrigger),
    AETHER_ENUM_VALUE(LeftSuper),
    AETHER_ENUM_VALUE(RightSuper)
)
