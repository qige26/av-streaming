/*
 * mac_keymap.c — macOS 物理键码（kVK_*）→ Windows 虚拟键（VK）纯 C 表
 *
 * 目的：按下 macOS 物理键位（与 Moonlight 的 SDL scancode 语义一致），发到主机侧的
 * Windows VK。左/右修饰键分别映射到 VK_L* / VK_R*；未映射键返回 0（调用方丢弃）。
 *
 * 数值取自 macOS HIToolbox Events.h 的 kVK_* 常量与 Windows WinUser.h 的 VK_*。
 * 本文件不 include 平台头，便于在 CI 上以纯 C 单测。
 */
#include "mac_keymap.h"

#include <stddef.h>

typedef struct {
    uint16_t kvk;
    uint16_t vk;
} MacKeyEntry;

static const MacKeyEntry kMap[] = {
    /* 字母与数字（ANSI 物理位置） */
    { 0,   0x41 }, /* A */      { 1,   0x53 }, /* S */
    { 2,   0x44 }, /* D */      { 3,   0x46 }, /* F */
    { 4,   0x48 }, /* H */      { 5,   0x47 }, /* G */
    { 6,   0x5A }, /* Z */      { 7,   0x58 }, /* X */
    { 8,   0x43 }, /* C */      { 9,   0x56 }, /* V */
    { 11,  0x42 }, /* B */      { 12,  0x51 }, /* Q */
    { 13,  0x57 }, /* W */      { 14,  0x45 }, /* E */
    { 15,  0x52 }, /* R */      { 16,  0x59 }, /* Y */
    { 17,  0x54 }, /* T */      { 18,  0x31 }, /* 1 */
    { 19,  0x32 }, /* 2 */      { 20,  0x33 }, /* 3 */
    { 21,  0x34 }, /* 4 */      { 22,  0x36 }, /* 6 */
    { 23,  0x35 }, /* 5 */      { 24,  0xBB }, /* = */
    { 25,  0x39 }, /* 9 */      { 26,  0x37 }, /* 7 */
    { 27,  0xBD }, /* - */      { 28,  0x38 }, /* 8 */
    { 29,  0x30 }, /* 0 */      { 30,  0xDD }, /* ] */
    { 31,  0x4F }, /* O */      { 32,  0x55 }, /* U */
    { 33,  0xDB }, /* [ */      { 34,  0x49 }, /* I */
    { 35,  0x50 }, /* P */      { 37,  0x4C }, /* L */
    { 38,  0x4A }, /* J */      { 39,  0xDE }, /* ' */
    { 40,  0x4B }, /* K */      { 41,  0xBA }, /* ; */
    { 42,  0xDC }, /* \ */      { 43,  0xBC }, /* , */
    { 44,  0xBF }, /* / */      { 45,  0x4E }, /* N */
    { 46,  0x4D }, /* M */      { 47,  0xBE }, /* . */
    { 50,  0xC0 }, /* ` */

    /* 控制键与空白 */
    { 36,  0x0D }, /* Return */      { 48,  0x09 }, /* Tab */
    { 49,  0x20 }, /* Space */       { 51,  0x08 }, /* Delete(Backspace) */
    { 53,  0x1B }, /* Escape */      { 76,  0x0D }, /* Keypad Enter */

    /* 修饰键（左右分别） */
    { 54,  0x5C }, /* Right Command -> VK_RWIN */
    { 55,  0x5B }, /* Left Command  -> VK_LWIN */
    { 56,  0xA0 }, /* Left Shift    -> VK_LSHIFT */
    { 57,  0x14 }, /* Caps Lock     -> VK_CAPITAL */
    { 58,  0xA4 }, /* Left Option   -> VK_LMENU */
    { 59,  0xA2 }, /* Left Control  -> VK_LCONTROL */
    { 60,  0xA1 }, /* Right Shift   -> VK_RSHIFT */
    { 61,  0xA5 }, /* Right Option  -> VK_RMENU */
    { 62,  0xA3 }, /* Right Control -> VK_RCONTROL */

    /* 方向与编辑键 */
    { 114, 0x2D }, /* Help/Insert */ { 115, 0x24 }, /* Home */
    { 116, 0x21 }, /* Page Up */     { 117, 0x2E }, /* Forward Delete */
    { 118, 0x73 }, /* F4 */          { 119, 0x23 }, /* End */
    { 120, 0x71 }, /* F2 */          { 121, 0x22 }, /* Page Down */
    { 122, 0x70 }, /* F1 */          { 123, 0x25 }, /* Left */
    { 124, 0x27 }, /* Right */       { 125, 0x28 }, /* Down */
    { 126, 0x26 }, /* Up */

    /* 功能键 */
    { 96,  0x74 }, /* F5 */  { 97,  0x75 }, /* F6 */
    { 98,  0x76 }, /* F7 */  { 99,  0x72 }, /* F3 */
    { 100, 0x77 }, /* F8 */  { 101, 0x78 }, /* F9 */
    { 103, 0x7A }, /* F11 */ { 105, 0x7C }, /* F13 */
    { 106, 0x7F }, /* F16 */ { 107, 0x7D }, /* F14 */
    { 109, 0x79 }, /* F10 */ { 111, 0x7B }, /* F12 */
    { 113, 0x7E }, /* F15 */ { 64,  0x80 }, /* F17 */
    { 79,  0x81 }, /* F18 */ { 80,  0x82 }, /* F19 */
    { 90,  0x83 }, /* F20 */

    /* 小键盘 */
    { 65,  0x6E }, /* Decimal */ { 67,  0x6A }, /* Multiply */
    { 69,  0x6B }, /* Plus */    { 71,  0x0C }, /* Clear */
    { 75,  0x6F }, /* Divide */  { 78,  0x6D }, /* Minus */
    { 81,  0xBB }, /* Equal */   { 82,  0x60 }, /* KP0 */
    { 83,  0x61 }, /* KP1 */     { 84,  0x62 }, /* KP2 */
    { 85,  0x63 }, /* KP3 */     { 86,  0x64 }, /* KP4 */
    { 87,  0x65 }, /* KP5 */     { 88,  0x66 }, /* KP6 */
    { 89,  0x67 }, /* KP7 */     { 91,  0x68 }, /* KP8 */
    { 92,  0x69 }, /* KP9 */
};

uint16_t mac_keymap_vk(uint16_t kvk)
{
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
        if (kMap[i].kvk == kvk) return kMap[i].vk;
    }
    return 0;
}

uint8_t mac_keymap_modifier_bit(uint16_t vk)
{
    switch (vk) {
    case 0xA0: case 0xA1: return 0x01; /* SHIFT */
    case 0xA2: case 0xA3: return 0x02; /* CTRL */
    case 0xA4: case 0xA5: return 0x04; /* ALT */
    case 0x5B: case 0x5C: return 0x08; /* META */
    default: return 0;
    }
}
