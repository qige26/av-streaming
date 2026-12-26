// ui_input_macos.mm — NSEvent 本地事件 → libcatcher 输入回传
//
// 与 Windows `ui_input_win32.cpp` 同一套语义：物理键位 → Windows VK、左右修饰键分开、
// 相对鼠标发增量、绝对模式映射到视频区域内的流内坐标、滚轮按上游 macOS 做法把精确滚动
// 夹到 [-1,1] 再乘 WHEEL_DELTA、热键 Ctrl+Option+Shift + F/Q/C/M/S。
// 不申请辅助功能权限，只在窗口为 key 时处理键事件。

#include "ui_internal_macos.h"
#include "mac_keymap.h"

#include <cmath>

namespace {

int button_from_event(NSEvent* ev)
{
    switch (ev.type) {
    case NSEventTypeLeftMouseDown:
    case NSEventTypeLeftMouseUp:
        return CATCHER_BUTTON_LEFT;
    case NSEventTypeRightMouseDown:
    case NSEventTypeRightMouseUp:
        return CATCHER_BUTTON_RIGHT;
    case NSEventTypeOtherMouseDown:
    case NSEventTypeOtherMouseUp:
        if (ev.buttonNumber == 2) return CATCHER_BUTTON_MIDDLE;
        if (ev.buttonNumber == 3) return CATCHER_BUTTON_X1;
        if (ev.buttonNumber == 4) return CATCHER_BUTTON_X2;
        return 0;
    default:
        return 0;
    }
}

bool is_mouse_down_event(NSEventType t)
{
    return t == NSEventTypeLeftMouseDown || t == NSEventTypeRightMouseDown ||
           t == NSEventTypeOtherMouseDown;
}

bool is_mouse_up_event(NSEventType t)
{
    return t == NSEventTypeLeftMouseUp || t == NSEventTypeRightMouseUp ||
           t == NSEventTypeOtherMouseUp;
}

bool is_mouse_move_event(NSEventType t)
{
    return t == NSEventTypeMouseMoved || t == NSEventTypeLeftMouseDragged ||
           t == NSEventTypeRightMouseDragged || t == NSEventTypeOtherMouseDragged;
}

}  // namespace

uint8_t UiInputMac::current_modifiers(NSEventModifierFlags flags) const
{
    uint8_t m = 0;
    const NSEventModifierFlags f = flags & NSEventModifierFlagDeviceIndependentFlagsMask;
    if (f & NSEventModifierFlagShift)   m |= CATCHER_MODIFIER_SHIFT;
    if (f & NSEventModifierFlagControl) m |= CATCHER_MODIFIER_CTRL;
    if (f & NSEventModifierFlagOption)  m |= CATCHER_MODIFIER_ALT;
    if (f & NSEventModifierFlagCommand) m |= CATCHER_MODIFIER_META;
    return m;
}

void UiInputMac::send_key(uint16_t vk, uint8_t action, uint8_t mods)
{
    if (client_ == nullptr || vk == 0 || vk > 0xFF) return;
    if (action == CATCHER_ACTION_PRESS) down_[vk & 0xFF] = true;
    else if (action == CATCHER_ACTION_RELEASE) down_[vk & 0xFF] = false;
    catcher_send_key(client_, (int32_t)vk, action, mods);
    ++key_events_;
}

void UiInputMac::release_all()
{
    rel_acc_x_ = rel_acc_y_ = 0.0;
    for (int vk = 1; vk < 256; ++vk) {
        if (down_[vk]) {
            down_[vk] = false;
            if (client_ != nullptr) catcher_send_key(client_, vk, CATCHER_ACTION_RELEASE, 0);
        }
    }
    for (int b = 1; b <= 5; ++b) {
        if (mouse_down_[b]) {
            mouse_down_[b] = false;
            if (client_ != nullptr) catcher_send_mouse_button(client_, b, CATCHER_ACTION_RELEASE);
        }
    }
}

bool UiInputMac::handle_hotkey(catcher_ui* ui, uint16_t kvk, NSEventModifierFlags flags)
{
    const NSEventModifierFlags f = flags & NSEventModifierFlagDeviceIndependentFlagsMask;
    const NSEventModifierFlags need = NSEventModifierFlagControl |
                                      NSEventModifierFlagOption |
                                      NSEventModifierFlagShift;
    if ((f & need) != need) return false;

    int32_t id = 0;
    switch (kvk) {
    case 3:  id = CATCHER_UI_HOTKEY_FULLSCREEN; break; /* F */
    case 12: id = CATCHER_UI_HOTKEY_QUIT;       break; /* Q */
    case 8:  id = CATCHER_UI_HOTKEY_CURSOR;     break; /* C */
    case 46: id = CATCHER_UI_HOTKEY_MOUSE_MODE; break; /* M */
    case 1:  id = CATCHER_UI_HOTKEY_STATS;      break; /* S */
    default: return false;
    }

    ui_emit(ui, CATCHER_UI_EV_HOTKEY, &id, sizeof(id));
    switch (id) {
    case CATCHER_UI_HOTKEY_FULLSCREEN:
        catcher_ui_set_fullscreen(ui, ui->window.fullscreen() ? 0 : 1);
        break;
    case CATCHER_UI_HOTKEY_QUIT:
        catcher_ui_request_quit(ui);
        break;
    case CATCHER_UI_HOTKEY_CURSOR:
        catcher_ui_set_cursor_captured(ui, ui->window.cursor_captured() ? 0 : 1);
        break;
    case CATCHER_UI_HOTKEY_MOUSE_MODE:
        catcher_ui_set_mouse_mode(ui, ui->mouse_absolute.load() ? 0 : 1);
        break;
    case CATCHER_UI_HOTKEY_STATS:
        catcher_ui_set_stats_overlay(ui, ui->stats_overlay.load() ? 0 : 1);
        break;
    default: break;
    }
    return true;
}

bool UiInputMac::handle_event(catcher_ui* ui, void* nsevent)
{
    NSEvent* ev = (__bridge NSEvent*)nsevent;
    if (ev == nil || ui == nullptr) return false;
    NSWindow* win = (__bridge NSWindow*)ui->window.ns_window();
    NSView* view = (__bridge NSView*)ui->window.ns_view();
    if (!win || !view) return false;

    const NSEventType type = ev.type;
    const NSEventModifierFlags flags = ev.modifierFlags;
    const NSEventModifierFlags flag_bits =
        flags & NSEventModifierFlagDeviceIndependentFlagsMask;

    // Cmd+Q 交给 AppKit 菜单 / NSApplicationDelegate 走 terminate:，不要发给主机。
    if ((flag_bits & NSEventModifierFlagCommand) &&
        !(flag_bits & (NSEventModifierFlagControl | NSEventModifierFlagOption)) &&
        ev.keyCode == 12) {
        return false;
    }

    switch (type) {
    case NSEventTypeKeyDown: {
        if (ev.isARepeat) return true; // 主机的 Sunshine 自己做按键重复，这里丢弃
        if (handle_hotkey(ui, ev.keyCode, flags)) return true;
        const uint16_t vk = mac_keymap_vk(ev.keyCode);
        if (vk != 0 && !down_[vk & 0xFF]) {
            const uint8_t mods = mac_keymap_modifier_bit(vk) ? 0 : current_modifiers(flags);
            send_key(vk, CATCHER_ACTION_PRESS, mods);
        }
        return true;
    }
    case NSEventTypeKeyUp: {
        const uint16_t vk = mac_keymap_vk(ev.keyCode);
        if (vk != 0 && down_[vk & 0xFF]) {
            const uint8_t mods = mac_keymap_modifier_bit(vk) ? 0 : current_modifiers(flags);
            send_key(vk, CATCHER_ACTION_RELEASE, mods);
        }
        return true;
    }
    case NSEventTypeFlagsChanged: {
        const uint16_t kvk = ev.keyCode;
        const uint16_t vk = mac_keymap_vk(kvk);
        if (vk == 0) return true;
        switch (kvk) {
        case 56: case 60: case 59: case 62: case 58: case 61:
        case 55: case 54: case 57:
            break;
        default:
            return true;
        }
        // 左右修饰键共用 NSEventModifierFlag；同时按左右 Shift 时只看标志位
        // 会把先松开的那一侧当成仍按下。flagsChanged 的 keyCode 指明的就是
        // 变化的那一侧，按本库记录的按下状态翻转即可。
        const bool pressed = !down_[vk & 0xFF];
        send_key(vk, pressed ? CATCHER_ACTION_PRESS : CATCHER_ACTION_RELEASE, 0);
        return true;
    }
    default:
        break;
    }

    if (client_ == nullptr) return true;
    if (is_mouse_down_event(type) || type == NSEventTypeScrollWheel) {
        // 标题栏/边框/关闭按钮不在内容视图里：交回 AppKit 处理，不能当成串流点击
        // 被首击捕获吞掉（否则相对模式下关不掉窗口也拖不动窗口）。
        NSPoint hp = [view convertPoint:ev.locationInWindow fromView:nil];
        if (!NSPointInRect(hp, [view bounds])) return false;
    }
    if (is_mouse_down_event(type)) {
        const bool key = [win isKeyWindow];
        const bool want_capture = (type == NSEventTypeLeftMouseDown) &&
                                  !ui->window.cursor_captured() &&
                                  !ui->mouse_absolute.load();
        if (!key || want_capture) {
            // 首次点击激活窗口；相对模式下同时进入光标捕获（吞掉这次点击，
            // 与 Windows WM_LBUTTONDOWN 的首击捕获语义一致）。
            [win makeKeyAndOrderFront:nil];
            if (want_capture) ui->window.set_cursor_captured(true);
            return true;
        }
    }
    if (![win isKeyWindow]) return true;

    if (is_mouse_down_event(type)) {
        int button = button_from_event(ev);
        if (button == 0) return true;
        const bool absolute = ui->mouse_absolute.load();
        if (absolute) {
            int vx = 0, vy = 0, vw = 0, vh = 0;
            if (ui->renderer.video_rect_client(&vx, &vy, &vw, &vh) && vw > 0 && vh > 0) {
                NSPoint p = [view convertPoint:ev.locationInWindow fromView:nil];
                if (p.x < vx || p.y < vy || p.x >= vx + vw || p.y >= vy + vh) {
                    return true; // 绝对模式忽略视频区外的按下
                }
            }
        }
        if (!mouse_down_[button]) {
            mouse_down_[button] = true;
            catcher_send_mouse_button(client_, button, CATCHER_ACTION_PRESS);
        }
        return true;
    }

    if (is_mouse_up_event(type)) {
        int button = button_from_event(ev);
        if (button != 0 && mouse_down_[button]) {
            mouse_down_[button] = false;
            catcher_send_mouse_button(client_, button, CATCHER_ACTION_RELEASE);
        }
        return true;
    }

    if (is_mouse_move_event(type)) {
        if (ui->mouse_absolute.load()) {
            int vx = 0, vy = 0, vw = 0, vh = 0;
            if (!ui->renderer.video_rect_client(&vx, &vy, &vw, &vh) || vw <= 0 || vh <= 0) {
                return true;
            }
            const int sw = stream_w_.load();
            const int sh = stream_h_.load();
            if (sw <= 0 || sh <= 0) return true;

            NSPoint p = [view convertPoint:ev.locationInWindow fromView:nil];
            if (p.x < vx) p.x = vx;
            if (p.x > vx + vw - 1) p.x = vx + vw - 1;
            if (p.y < vy) p.y = vy;
            if (p.y > vy + vh - 1) p.y = vy + vh - 1;
            int sx = (int)std::lround((p.x - vx) * (double)(sw - 1) / (double)(vw > 1 ? vw - 1 : 1));
            int sy = (int)std::lround((p.y - vy) * (double)(sh - 1) / (double)(vh > 1 ? vh - 1 : 1));
            if (sx < 0) sx = 0;
            if (sx > sw - 1) sx = sw - 1;
            if (sy < 0) sy = 0;
            if (sy > sh - 1) sy = sh - 1;
            catcher_send_mouse_position(client_, sx, sy);
        }
        else {
            // NSEvent.deltaY 在 AppKit 屏幕坐标里向上为正；Windows/协议向下为正。
            rel_acc_x_ += (double)ev.deltaX;
            rel_acc_y_ += -(double)ev.deltaY;
            const int ix = (int)rel_acc_x_;
            const int iy = (int)rel_acc_y_;
            if (ix != 0 || iy != 0) {
                rel_acc_x_ -= ix;
                rel_acc_y_ -= iy;
                catcher_send_mouse_move(client_, ix, iy);
            }
        }
        return true;
    }

    if (type == NSEventTypeScrollWheel) {
        if (ui->mouse_absolute.load()) {
            int vx = 0, vy = 0, vw = 0, vh = 0;
            if (ui->renderer.video_rect_client(&vx, &vy, &vw, &vh) && vw > 0 && vh > 0) {
                NSPoint p = [view convertPoint:ev.locationInWindow fromView:nil];
                if (p.x < vx || p.y < vy || p.x >= vx + vw || p.y >= vy + vh) return true;
            }
        }
        double vy = (double)ev.scrollingDeltaY;
        double vx = (double)ev.scrollingDeltaX;
        if (vy > 1.0) vy = 1.0;
        if (vy < -1.0) vy = -1.0;
        if (vx > 1.0) vx = 1.0;
        if (vx < -1.0) vx = -1.0;
        const int32_t vertical = (int32_t)std::lround(vy * 120.0);
        const int32_t horizontal = (int32_t)std::lround(vx * 120.0);
        if (vertical != 0 || horizontal != 0) {
            catcher_send_scroll(client_, vertical, horizontal);
        }
        return true;
    }

    return false;
}

bool ui_input_handle_event(catcher_ui* ui, void* nsevent)
{
    if (ui == nullptr) return false;
    return ui->input.handle_event(ui, nsevent);
}
