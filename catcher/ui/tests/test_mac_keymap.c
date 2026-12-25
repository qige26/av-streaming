/*
 * test_mac_keymap.c — mac_keymap 纯 C 单测（已知映射、左右修饰键、未映射=0）
 */
#include "mac_keymap.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
static void check(int cond, const char* what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        ++g_fail;
    }
}

int main(void)
{
    check(mac_keymap_vk(0) == 0x41, "kVK_ANSI_A -> VK 'A'");
    check(mac_keymap_vk(12) == 0x51, "kVK_ANSI_Q -> VK 'Q'");
    check(mac_keymap_vk(36) == 0x0D, "kVK_Return -> VK_RETURN");
    check(mac_keymap_vk(49) == 0x20, "kVK_Space -> VK_SPACE");
    check(mac_keymap_vk(53) == 0x1B, "kVK_Escape -> VK_ESCAPE");
    check(mac_keymap_vk(123) == 0x25, "kVK_LeftArrow -> VK_LEFT");
    check(mac_keymap_vk(126) == 0x26, "kVK_UpArrow -> VK_UP");
    check(mac_keymap_vk(56) == 0xA0, "kVK_Shift -> VK_LSHIFT");
    check(mac_keymap_vk(60) == 0xA1, "kVK_RightShift -> VK_RSHIFT");
    check(mac_keymap_vk(59) == 0xA2, "kVK_Control -> VK_LCONTROL");
    check(mac_keymap_vk(62) == 0xA3, "kVK_RightControl -> VK_RCONTROL");
    check(mac_keymap_vk(58) == 0xA4, "kVK_Option -> VK_LMENU");
    check(mac_keymap_vk(61) == 0xA5, "kVK_RightOption -> VK_RMENU");
    check(mac_keymap_vk(55) == 0x5B, "kVK_Command -> VK_LWIN");
    check(mac_keymap_vk(54) == 0x5C, "kVK_RightCommand -> VK_RWIN");
    check(mac_keymap_vk(63) == 0, "kVK_Function 未映射 = 0");
    check(mac_keymap_vk(0xFFFF) == 0, "未知键码 = 0");

    check(mac_keymap_modifier_bit(0xA0) == 0x01, "LShift 修饰位");
    check(mac_keymap_modifier_bit(0xA1) == 0x01, "RShift 修饰位");
    check(mac_keymap_modifier_bit(0xA2) == 0x02, "LCtrl 修饰位");
    check(mac_keymap_modifier_bit(0xA3) == 0x02, "RCtrl 修饰位");
    check(mac_keymap_modifier_bit(0xA4) == 0x04, "LOption 修饰位");
    check(mac_keymap_modifier_bit(0x5B) == 0x08, "LCommand 修饰位");
    check(mac_keymap_modifier_bit(0x41) == 0, "普通字母不是修饰键");
    check(mac_keymap_modifier_bit(0) == 0, "未映射键不是修饰键");

    printf(g_fail == 0 ? "PASS\n" : "FAILURES: %d\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
