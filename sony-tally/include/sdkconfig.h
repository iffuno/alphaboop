#pragma once

// Extend the ESP32 BLE GATT client's characteristic cache. Sony Alpha exposes
// more than the Arduino framework's default 40 entries during discovery.
#include_next "sdkconfig.h"
#undef CONFIG_BT_GATTC_MAX_CACHE_CHAR
#define CONFIG_BT_GATTC_MAX_CACHE_CHAR 100
