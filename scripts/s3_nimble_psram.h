// Boards with PSRAM (BOARD_HAS_PSRAM): NimBLE's host (mbuf and HCI pools, connection and GATT structures) allocated
// from PSRAM instead of internal RAM. Measured on an X4 Pro (13/10/2026): the stack takes 46,508 B of internal RAM
// instead of 68,152 B and the radio stays up at Home. The controller (libbtdm) and the task stacks stay in internal RAM
// whatever this says.
//
// Included on the command line (-include), so it lands after the prebuilt sdkconfig.h, which sets
// CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL; the host source is compiled here, so the change takes effect.
// FREEINK_BLE_STACK_IN_PSRAM tells lib/BlePageTurner/src/RadioPolicy.h to use the S3 profile that was
// measured with exactly this setting. FREEINK_BLE_PROFILE_C61 picks the C61 profile instead, PSRAM or not: the C61
// controller is not the S3's.
#pragma once
#include <sdkconfig.h>

// C3 (X3 and original X4): match CrossPoint 2.1.0's single-remote buffer
// budgets. Override only NimBLE-Arduino's host pools, not the prebuilt
// controller or its sdkconfig. The Arduino defaults allocate 24 of each.
#if CONFIG_IDF_TARGET_ESP32C3 && defined(FREEINK_CAP_BLE_HID_HOST) && FREEINK_CAP_BLE_HID_HOST
#define MYNEWT_VAL_MSYS_2_BLOCK_COUNT 12
#define MYNEWT_VAL_BLE_TRANSPORT_ACL_FROM_LL_COUNT 8
#endif

#ifdef BOARD_HAS_PSRAM
#undef CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL
#define CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL 1
#define FREEINK_BLE_STACK_IN_PSRAM 1
#endif
#if CONFIG_IDF_TARGET_ESP32C61
#define FREEINK_BLE_PROFILE_C61 1
#endif
