/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/ExternalSurfaceInput.h>
#include <LibWebCommon/UIEvents/KeyCode.h>
#include <LibWebCommon/UIEvents/MouseButton.h>

namespace Compositor {

// From linux/input-event-codes.h, which is Linux's own.
static constexpr u32 BTN_LEFT = 0x110;
static constexpr u32 BTN_RIGHT = 0x111;
static constexpr u32 BTN_MIDDLE = 0x112;
static constexpr u32 BTN_SIDE = 0x113;
static constexpr u32 BTN_EXTRA = 0x114;

u32 evdev_code_for_mouse_button(u32 button)
{
    using enum Web::UIEvents::MouseButton;
    switch (static_cast<Web::UIEvents::MouseButton>(button)) {
    case Primary:
        return BTN_LEFT;
    case Secondary:
        return BTN_RIGHT;
    case Middle:
        return BTN_MIDDLE;
    case Backward:
        return BTN_SIDE;
    case Forward:
        return BTN_EXTRA;
    default:
        return 0;
    }
}

// NB: A key that a US layout types with Shift is its unshifted key: the page hears Shift as a key of its own.
u32 evdev_code_for_key(u32 key)
{
    using namespace Web::UIEvents;
    switch (static_cast<KeyCode>(key)) {
    case Key_Escape:
        return 1;
    case Key_1:
    case Key_ExclamationPoint:
        return 2;
    case Key_2:
    case Key_AtSign:
        return 3;
    case Key_3:
    case Key_Hashtag:
        return 4;
    case Key_4:
    case Key_Dollar:
        return 5;
    case Key_5:
    case Key_Percent:
        return 6;
    case Key_6:
    case Key_Circumflex:
        return 7;
    case Key_7:
    case Key_Ampersand:
        return 8;
    case Key_8:
    case Key_Asterisk:
        return 9;
    case Key_9:
    case Key_LeftParen:
        return 10;
    case Key_0:
    case Key_RightParen:
        return 11;
    case Key_Minus:
    case Key_Underscore:
        return 12;
    case Key_Equal:
    case Key_Plus:
        return 13;
    case Key_Backspace:
        return 14;
    case Key_Tab:
        return 15;
    case Key_Q:
        return 16;
    case Key_W:
        return 17;
    case Key_E:
        return 18;
    case Key_R:
        return 19;
    case Key_T:
        return 20;
    case Key_Y:
        return 21;
    case Key_U:
        return 22;
    case Key_I:
        return 23;
    case Key_O:
        return 24;
    case Key_P:
        return 25;
    case Key_LeftBracket:
    case Key_LeftBrace:
        return 26;
    case Key_RightBracket:
    case Key_RightBrace:
        return 27;
    case Key_Return:
        return 28;
    case Key_LeftControl:
        return 29;
    case Key_A:
        return 30;
    case Key_S:
        return 31;
    case Key_D:
        return 32;
    case Key_F:
        return 33;
    case Key_G:
        return 34;
    case Key_H:
        return 35;
    case Key_J:
        return 36;
    case Key_K:
        return 37;
    case Key_L:
        return 38;
    case Key_Semicolon:
    case Key_Colon:
        return 39;
    case Key_Apostrophe:
    case Key_DoubleQuote:
        return 40;
    case Key_Backtick:
    case Key_Tilde:
        return 41;
    case Key_LeftShift:
        return 42;
    case Key_Backslash:
    case Key_Pipe:
        return 43;
    case Key_Z:
        return 44;
    case Key_X:
        return 45;
    case Key_C:
        return 46;
    case Key_V:
        return 47;
    case Key_B:
        return 48;
    case Key_N:
        return 49;
    case Key_M:
        return 50;
    case Key_Comma:
    case Key_LessThan:
        return 51;
    case Key_Period:
    case Key_GreaterThan:
        return 52;
    case Key_Slash:
    case Key_QuestionMark:
        return 53;
    case Key_RightShift:
        return 54;
    case Key_LeftAlt:
        return 56;
    case Key_Space:
        return 57;
    case Key_CapsLock:
        return 58;
    case Key_F1:
    case Key_F2:
    case Key_F3:
    case Key_F4:
    case Key_F5:
    case Key_F6:
    case Key_F7:
    case Key_F8:
    case Key_F9:
    case Key_F10:
        return 59 + (key - Key_F1);
    case Key_NumLock:
        return 69;
    case Key_ScrollLock:
        return 70;
    case Key_F11:
        return 87;
    case Key_F12:
        return 88;
    case Key_RightControl:
        return 97;
    case Key_RightAlt:
    case Key_AltGr:
        return 100;
    case Key_Home:
        return 102;
    case Key_Up:
        return 103;
    case Key_PageUp:
        return 104;
    case Key_Left:
        return 105;
    case Key_Right:
        return 106;
    case Key_End:
        return 107;
    case Key_Down:
        return 108;
    case Key_PageDown:
        return 109;
    case Key_Insert:
        return 110;
    case Key_Delete:
        return 111;
    case Key_LeftSuper:
    case Key_LeftGUI:
        return 125;
    case Key_RightSuper:
    case Key_RightGUI:
        return 126;
    case Key_Menu:
        return 127;
    default:
        return 0;
    }
}

}
