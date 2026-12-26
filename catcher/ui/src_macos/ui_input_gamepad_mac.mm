// ui_input_gamepad_mac.mm — GameController 框架手柄捕获
//
// 发现/断开走 GameController 通知（主线程队列）；每个 extendedGamepad 的
// valueChangedHandler 在主线程更新一份快照（带锁）；轮询线程只读取快照并
// catcher_send_gamepad* 回传（失败则下一拍重试，避免"会话起来前按下的状态被吞"）。
// 死区与 Windows XInput 实现一致：摇杆径向 7849、扳机阈值 30/255。

#include "ui_internal_macos.h"

#import <GameController/GameController.h>

#include <cmath>
#include <cstring>

namespace {

constexpr uint32_t kSendableButtons =
    CATCHER_GAMEPAD_DPAD_UP | CATCHER_GAMEPAD_DPAD_DOWN |
    CATCHER_GAMEPAD_DPAD_LEFT | CATCHER_GAMEPAD_DPAD_RIGHT |
    CATCHER_GAMEPAD_START | CATCHER_GAMEPAD_BACK |
    CATCHER_GAMEPAD_LEFT_THUMB | CATCHER_GAMEPAD_RIGHT_THUMB |
    CATCHER_GAMEPAD_LEFT_SHOULDER | CATCHER_GAMEPAD_RIGHT_SHOULDER |
    CATCHER_GAMEPAD_A | CATCHER_GAMEPAD_B | CATCHER_GAMEPAD_X | CATCHER_GAMEPAD_Y;

constexpr int kPollIntervalMs = 8;
constexpr int kStickDeadzone = 7849;
constexpr float kTriggerThreshold = 30.0f / 255.0f;

void apply_stick_deadzone(int16_t& x, int16_t& y, int deadzone)
{
    const double mag = std::sqrt((double)x * (double)x + (double)y * (double)y);
    if (mag <= (double)deadzone) {
        x = 0;
        y = 0;
        return;
    }
    double scaled = (mag - (double)deadzone) / (32767.0 - (double)deadzone);
    if (scaled > 1.0) scaled = 1.0;
    const double k = scaled * 32767.0 / mag;
    double nx = (double)x * k;
    double ny = (double)y * k;
    if (nx > 32767.0) nx = 32767.0;
    if (nx < -32768.0) nx = -32768.0;
    if (ny > 32767.0) ny = 32767.0;
    if (ny < -32768.0) ny = -32768.0;
    x = (int16_t)nx;
    y = (int16_t)ny;
}

int16_t axis_to_i16(float v)
{
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (int16_t)std::lround(v * (v < 0.0f ? 32768.0f : 32767.0f));
}

uint32_t type_from_controller(GCController* c)
{
    if (![c respondsToSelector:@selector(productCategory)]) {
        return CATCHER_GAMEPAD_TYPE_UNKNOWN;
    }
    NSString* cat = c.productCategory;
    if (cat == nil) return CATCHER_GAMEPAD_TYPE_UNKNOWN;
    if ([cat localizedCaseInsensitiveContainsString:@"Xbox"]) return CATCHER_GAMEPAD_TYPE_XBOX;
    if ([cat localizedCaseInsensitiveContainsString:@"DualSense"] ||
        [cat localizedCaseInsensitiveContainsString:@"DualShock"] ||
        [cat localizedCaseInsensitiveContainsString:@"PlayStation"]) {
        return CATCHER_GAMEPAD_TYPE_PS;
    }
    if ([cat localizedCaseInsensitiveContainsString:@"Switch"] ||
        [cat localizedCaseInsensitiveContainsString:@"Nintendo"]) {
        return CATCHER_GAMEPAD_TYPE_NINTENDO;
    }
    return CATCHER_GAMEPAD_TYPE_UNKNOWN;
}

}  // namespace

UiInputGamepadMac::~UiInputGamepadMac()
{
    // 析构只在主线程（destroy 路径）；shutdown() 已经收尾。
    stop();
}

uint8_t UiInputGamepadMac::trigger_value(float v) const
{
    if (v <= kTriggerThreshold) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)std::lround(v * 255.0f);
}

void UiInputGamepadMac::init_watcher()
{
    if (!ui_on_main_thread()) {
        UI_LOG_WARN("gamepad init_watcher 不在主线程，跳过（手柄通知将不可用）");
        return;
    }
    if (observer_connect_ != nullptr) return;
    if (!alive_) alive_ = std::make_shared<std::atomic<bool>>(true);
    alive_->store(true);

    UiInputGamepadMac* self = this;
    auto alive = alive_;
    id t1 = [[NSNotificationCenter defaultCenter]
        addObserverForName:GCControllerDidConnectNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification* note) {
                    if (!alive->load()) return;
                    GCController* c = (GCController*)note.object;
                    if (c && self) self->on_controller_connected((__bridge void*)c);
                }];
    id t2 = [[NSNotificationCenter defaultCenter]
        addObserverForName:GCControllerDidDisconnectNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification* note) {
                    if (!alive->load()) return;
                    GCController* c = (GCController*)note.object;
                    if (c && self) self->on_controller_disconnected((__bridge void*)c);
                }];
    observer_connect_ = ui_retain_obj(t1);
    observer_disconnect_ = ui_retain_obj(t2);

    for (GCController* c in [GCController controllers]) {
        on_controller_connected((__bridge void*)c);
    }
}

void UiInputGamepadMac::shutdown()
{
    stop();
    if (alive_) alive_->store(false);
    if (ui_on_main_thread()) {
        if (observer_connect_) {
            [[NSNotificationCenter defaultCenter] removeObserver:(__bridge id)observer_connect_];
            ui_release_obj(observer_connect_);
            observer_connect_ = nullptr;
        }
        if (observer_disconnect_) {
            [[NSNotificationCenter defaultCenter] removeObserver:(__bridge id)observer_disconnect_];
            ui_release_obj(observer_disconnect_);
            observer_disconnect_ = nullptr;
        }
        std::lock_guard<std::mutex> g(mu_);
        for (int i = 0; i < kSlots; ++i) {
            if (snap_[i].present && snap_[i].controller != nullptr) {
                GCController* c = (__bridge GCController*)snap_[i].controller;
                if (c.extendedGamepad) c.extendedGamepad.valueChangedHandler = nil;
                ui_release_obj(snap_[i].controller);
            }
            snap_[i] = SlotSnapshot{};
        }
    }
    client_ = nullptr;
}

bool UiInputGamepadMac::start()
{
    if (running_.load()) return false;
    want_stop_.store(false);
    running_.store(true);
    try {
        thread_ = std::thread([this] { poll_loop(); });
    }
    catch (...) {
        running_.store(false);
        return false;
    }
    return true;
}

void UiInputGamepadMac::stop()
{
    running_.store(false);
    want_stop_.store(true);
    if (thread_.joinable()) thread_.join();
    want_stop_.store(false);

    if (client_ == nullptr) return;
    for (int i = 0; i < kSlots; ++i) {
        if (sent_[i].present) {
            catcher_send_gamepad_departure(client_, i);
            sent_[i] = SlotSent{};
        }
    }
}

void UiInputGamepadMac::on_controller_connected(void* controller_ptr)
{
    if (controller_ptr == nullptr) return;
    GCController* c = (__bridge GCController*)controller_ptr;
    GCExtendedGamepad* gp = c.extendedGamepad;
    if (gp == nil) {
        UI_LOG_WARN("手柄 %s 没有 extendedGamepad，忽略", c.vendorName ? c.vendorName.UTF8String : "?");
        return;
    }

    int slot = -1;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (int i = 0; i < kSlots; ++i) {
            if (!snap_[i].present) { slot = i; break; }
        }
        if (slot < 0) {
            UI_LOG_WARN("手柄槽位已满（%d），忽略新接入的手柄", kSlots);
            return;
        }
        void* retained = (__bridge_retained void*)c;
        snap_[slot] = SlotSnapshot{};
        snap_[slot].present = true;
        snap_[slot].controller = retained;
        snap_[slot].type = type_from_controller(c);
        snap_[slot].supported_buttons = kSendableButtons;
        snap_[slot].capabilities = CATCHER_GAMEPAD_CAP_ANALOG_TRIGGERS;
    }

    UiInputGamepadMac* self = this;
    auto alive = alive_;
    const int slot_copy = slot;
    gp.valueChangedHandler = ^(GCExtendedGamepad* gamepad, GCControllerElement* element) {
        (void)gamepad;
        (void)element;
        if (alive && alive->load() && self) self->on_extended_value_changed(slot_copy);
    };
    on_extended_value_changed(slot);
    UI_LOG_INFO("手柄槽位 %d 接入：%s", slot, c.vendorName ? c.vendorName.UTF8String : "unknown");
}

void UiInputGamepadMac::on_controller_disconnected(void* controller_ptr)
{
    if (controller_ptr == nullptr) return;
    int slot = -1;
    void* cptr = nullptr;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (int i = 0; i < kSlots; ++i) {
            if (snap_[i].present && snap_[i].controller == controller_ptr) {
                slot = i;
                cptr = snap_[i].controller;
                snap_[i].present = false;
                snap_[i].controller = nullptr;
                snap_[i].buttons = 0;
                snap_[i].lt = snap_[i].rt = 0;
                snap_[i].lx = snap_[i].ly = snap_[i].rx = snap_[i].ry = 0;
                break;
            }
        }
    }
    if (slot < 0) return;
    if (cptr != nullptr) {
        GCController* c = (__bridge GCController*)cptr;
        if (c.extendedGamepad) c.extendedGamepad.valueChangedHandler = nil;
        ui_release_obj(cptr);
        UI_LOG_INFO("手柄槽位 %d 断开", slot);
    }
}

void UiInputGamepadMac::on_extended_value_changed(int slot)
{
    if (slot < 0 || slot >= kSlots) return;
    std::lock_guard<std::mutex> g(mu_);
    if (!snap_[slot].present || snap_[slot].controller == nullptr) return;
    GCController* c = (__bridge GCController*)snap_[slot].controller;
    GCExtendedGamepad* gp = c.extendedGamepad;
    if (gp == nil) return;

    uint32_t buttons = 0;
    if (gp.dpad.up.isPressed) buttons |= CATCHER_GAMEPAD_DPAD_UP;
    if (gp.dpad.down.isPressed) buttons |= CATCHER_GAMEPAD_DPAD_DOWN;
    if (gp.dpad.left.isPressed) buttons |= CATCHER_GAMEPAD_DPAD_LEFT;
    if (gp.dpad.right.isPressed) buttons |= CATCHER_GAMEPAD_DPAD_RIGHT;
    if (gp.buttonA.isPressed) buttons |= CATCHER_GAMEPAD_A;
    if (gp.buttonB.isPressed) buttons |= CATCHER_GAMEPAD_B;
    if (gp.buttonX.isPressed) buttons |= CATCHER_GAMEPAD_X;
    if (gp.buttonY.isPressed) buttons |= CATCHER_GAMEPAD_Y;
    if (gp.leftShoulder.isPressed) buttons |= CATCHER_GAMEPAD_LEFT_SHOULDER;
    if (gp.rightShoulder.isPressed) buttons |= CATCHER_GAMEPAD_RIGHT_SHOULDER;
    if (gp.leftThumbstickButton && gp.leftThumbstickButton.isPressed)
        buttons |= CATCHER_GAMEPAD_LEFT_THUMB;
    if (gp.rightThumbstickButton && gp.rightThumbstickButton.isPressed)
        buttons |= CATCHER_GAMEPAD_RIGHT_THUMB;
    if (gp.buttonMenu.isPressed) buttons |= CATCHER_GAMEPAD_START;
    if (gp.buttonOptions.isPressed) buttons |= CATCHER_GAMEPAD_BACK;

    int16_t lx = axis_to_i16(gp.leftThumbstick.xAxis.value);
    int16_t ly = axis_to_i16(gp.leftThumbstick.yAxis.value);
    int16_t rx = axis_to_i16(gp.rightThumbstick.xAxis.value);
    int16_t ry = axis_to_i16(gp.rightThumbstick.yAxis.value);
    apply_stick_deadzone(lx, ly, kStickDeadzone);
    apply_stick_deadzone(rx, ry, kStickDeadzone);

    SlotSnapshot& s = snap_[slot];
    s.present = true;
    s.buttons = buttons & kSendableButtons;
    s.lt = trigger_value(gp.leftTrigger.value);
    s.rt = trigger_value(gp.rightTrigger.value);
    s.lx = lx; s.ly = ly; s.rx = rx; s.ry = ry;
}

void UiInputGamepadMac::poll_once()
{
    SlotSnapshot local[kSlots];
    {
        std::lock_guard<std::mutex> g(mu_);
        for (int i = 0; i < kSlots; ++i) local[i] = snap_[i];
    }

    for (int i = 0; i < kSlots; ++i) {
        if (client_ == nullptr) return;
        const SlotSnapshot& s = local[i];
        SlotSent& sent = sent_[i];

        if (s.present) {
            if (!sent.present) {
                if (catcher_send_gamepad_arrival(client_, i, (int32_t)s.type,
                                                 s.supported_buttons, s.capabilities) == CATCHER_OK) {
                    sent = SlotSent{};
                    sent.present = true;
                    ++arrivals_;
                }
                else {
                    continue; // 会话未就绪，下次重试
                }
            }
            const bool changed = sent.buttons != s.buttons || sent.lt != s.lt || sent.rt != s.rt ||
                                 sent.lx != s.lx || sent.ly != s.ly ||
                                 sent.rx != s.rx || sent.ry != s.ry;
            if (changed) {
                if (catcher_send_gamepad(client_, i, s.buttons, s.lt, s.rt,
                                         s.lx, s.ly, s.rx, s.ry) == CATCHER_OK) {
                    sent.buttons = s.buttons;
                    sent.lt = s.lt; sent.rt = s.rt;
                    sent.lx = s.lx; sent.ly = s.ly;
                    sent.rx = s.rx; sent.ry = s.ry;
                    ++packets_sent_;
                }
            }
        }
        else if (sent.present) {
            if (catcher_send_gamepad_departure(client_, i) == CATCHER_OK) {
                sent = SlotSent{};
            }
        }
    }
}

void UiInputGamepadMac::poll_loop()
{
    while (running_.load()) {
        poll_once();
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollIntervalMs));
    }
}
