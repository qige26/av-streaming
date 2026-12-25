/* mac_keymap.h — macOS 物理键码（kVK_*）→ Windows 虚拟键（VK）纯 C 表 */
#ifndef CATCHER_MAC_KEYMAP_H
#define CATCHER_MAC_KEYMAP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 Windows VK（1..254）；未映射返回 0。 */
uint16_t mac_keymap_vk(uint16_t kvk);

/* 修饰键位掩码（与 catcher.h 的 CATCHER_MODIFIER_* 同值）。 */
uint8_t mac_keymap_modifier_bit(uint16_t vk);

#ifdef __cplusplus
}
#endif

#endif /* CATCHER_MAC_KEYMAP_H */
