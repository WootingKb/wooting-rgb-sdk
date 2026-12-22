/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

/*
 * Build and run from the repository root on macOS or Linux.
 * On Linux, replace hidapi with hidapi-hidraw in the pkg-config command.
 * The tests supply the HID functions, so only the HIDAPI headers are needed.
 *
 *   cc -Wall -Werror -Isrc $(pkg-config --cflags hidapi) \
 *     tests/lightbar.c src/wooting-rgb-sdk.c src/wooting-usb.c -o lightbar-test
 *   ./lightbar-test
 */
#include "wooting-rgb-sdk.h"
#include <assert.h>
#include <hidapi.h>
#include <stdio.h>
#include <string.h>

// Default to multi-report 80HE keyboards unless a test overrides the device.
static struct hid_device_info devices[] = {
    {.path = "A", .usage_page = 0xff55},
    {.path = "B", .usage_page = 0xff55},
};
static const uint8_t enabled[] = {0x08, 1, 0x18, 0, 0x20, 127};
static const uint8_t inherited[] = {0x08, 1, 0x18, 1, 0x20, 127};
static const uint8_t disabled[] = {0x08, 0};
static const uint8_t malformed[] = {0x08, 1, 0x12, 8, 1};

static struct {
  const uint8_t *profile;
  size_t length;
  uint8_t slot, command;
  uint8_t report[2047];
  hid_device *last_writer;
  int profile_requests, writes, resets, closes, callbacks;
  bool padded, short_write, unplugged, fail_read, fail_write, fail_second_reset;
} mock;

struct hid_device_info *hid_enumerate(unsigned short vid, unsigned short pid) {
  if (mock.unplugged || vid != 0x31e3 || pid != devices[0].product_id) {
    return NULL;
  }
  return devices;
}

void hid_free_enumeration(struct hid_device_info *devs) { (void)devs; }

hid_device *hid_open_path(const char *path) {
  return (hid_device *)&devices[path[0] == 'B'];
}

int hid_get_report_descriptor(hid_device *dev, unsigned char *buf, size_t size) {
  assert(devices[0].usage_page == 0x1337);
  return -1;
}

void hid_close(hid_device *dev) { mock.closes++; }

int hid_send_feature_report(hid_device *dev, const unsigned char *data,
                            size_t size) {
  if (mock.unplugged) {
    return -1;
  }
  bool multi = devices[0].usage_page == 0xff55;
  assert(size == 8 && data[0] == (multi ? 1 : 0));
  assert(data[1] == (multi ? 0xd1 : 0xd0) && data[2] == 0xda);
  mock.command = data[3];
  if (mock.command == 0x0b || mock.command == 0x42) {
    mock.profile_requests++;
  }
  if (mock.command == WOOTING_RESET_ALL_COMMAND) {
    mock.resets++;
    if (mock.fail_second_reset && dev == (hid_device *)&devices[1]) {
      return -1;
    }
  } else if (mock.command == 0x42) {
    assert(data[4] == mock.slot);
  }
  return (int)size;
}

int hid_read_timeout(hid_device *dev, unsigned char *data, size_t size,
                     int milliseconds) {
  if (mock.unplugged || mock.fail_read) {
    return -1;
  }
  if (devices[0].usage_page == 0x1337) {
    memset(data, 0, size);
    return (int)size;
  }
  uint8_t active[] = {mock.slot, 0};
  const uint8_t *body = mock.command == 0x42 ? mock.profile : active;
  size_t length = mock.command == 0x42 ? mock.length : sizeof(active);
  uint8_t header[] = {1, 0xd1, 0xda, mock.command, 0x88,
                      (uint8_t)length, (uint8_t)(length >> 8)};
  assert(size >= sizeof(header) + length);
  memcpy(data, header, sizeof(header));
  memcpy(data + sizeof(header), body, length);
  return (int)(sizeof(header) + length);
}

int hid_write(hid_device *dev, const unsigned char *data, size_t size) {
  if (mock.unplugged || mock.fail_write) {
    return -1;
  }
  assert((size == 33 && data[0] == 1) || (size == 63 && data[0] == 2));
  assert(data[1] == 0xd1 && data[2] == 0xda && data[3] == 0x20);
  assert((data[4] & 1) == 0); // Never save to flash.
  assert(7u + data[5] + (data[6] << 8) <= size);
  mock.writes++;
  mock.last_writer = dev;
  memcpy(mock.report, data, size);
  if (mock.short_write) {
    return (int)size - 1;
  }
  return mock.padded ? (int)sizeof(mock.report) : (int)size;
}

static void disconnected(void) { mock.callbacks++; }

static void setup(void) {
  assert(wooting_usb_device_count() == 0);
  memset(&mock, 0, sizeof(mock));
  devices[0].next = NULL;
  devices[0].product_id = 0x1400;
  devices[0].usage_page = 0xff55;
  mock.profile = enabled;
  mock.length = sizeof(enabled);
  wooting_rgb_set_disconnected_cb(disconnected);
}

static void check_restore(uint8_t slot, const uint8_t *expected, size_t length) {
  assert(mock.report[4] == slot << 1);
  assert(mock.report[5] + (mock.report[6] << 8) == (int)length);
  assert(memcmp(mock.report + 7, expected, length) == 0);
}

static void check_unsupported_lightbar(void) {
  uint8_t colors[WOOTING_LIGHTBAR_LEDS * 3] = {0};
  assert(!wooting_rgb_direct_reset_lightbar());
  assert(!wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(!wooting_rgb_direct_set_lightbar_colors(colors));
  assert(wooting_rgb_reset_rgb());
  assert(wooting_rgb_close());
  assert(mock.resets == 2 && mock.closes == 1 && mock.callbacks == 0);
  assert(mock.profile_requests == 0 && mock.writes == 0);
}

static void test_lightbar_support(void) {
  setup();
  devices[0].product_id = 0x1340; // 60HE V2 with multi-report firmware.
  check_unsupported_lightbar();

  setup();
  devices[0].usage_page = 0x1337; // 80HE without multi-report firmware.
  check_unsupported_lightbar();

  setup();
  mock.unplugged = true;
  assert(!wooting_rgb_direct_reset_lightbar());
  mock.unplugged = false;
  assert(wooting_rgb_direct_reset_lightbar());
  assert(mock.profile_requests == 0 && mock.writes == 0);
  assert(wooting_rgb_close());
}

static void test_per_led_colors(void) {
  setup();
  assert(!wooting_rgb_direct_set_lightbar_colors(NULL));
  assert(wooting_usb_device_count() == 0);

  uint8_t colors[WOOTING_LIGHTBAR_LEDS * 3] = {
      255, 0, 0,   255, 125, 0, 255, 255, 0, 125, 255, 0, 0, 255, 0,
      0, 255, 255, 0, 0, 255,   125, 0, 255, 255, 0, 255, 255, 255, 255};
  mock.slot = 2;
  assert(wooting_rgb_direct_set_lightbar_colors(colors));
  const uint8_t header[] = {2, 0xd1, 0xda, 0x20, 4, 49, 0,
                            8, 1, 0x12, 40, 0x3a, 38, 0x0a, 30};
  const uint8_t range[] = {0x12, 4, 8, 0, 0x10, 9, 0x18, 0, 0x20, 255, 1};
  assert(!memcmp(mock.report, header, sizeof(header)));
  assert(!memcmp(mock.report + 15, colors, sizeof(colors)));
  assert(!memcmp(mock.report + 45, range, sizeof(range)));
  assert(wooting_rgb_direct_set_lightbar_colors(colors));
  assert(mock.writes == 1);

  // A change in the last channel must invalidate the cached frame.
  colors[sizeof(colors) - 1] = 0;
  assert(wooting_rgb_direct_set_lightbar_colors(colors));
  assert(mock.writes == 2 && !memcmp(mock.report + 15, colors, sizeof(colors)));
  uint8_t saved[49];
  memcpy(saved, mock.report + 7, sizeof(saved));
  assert(wooting_rgb_direct_reset_lightbar());
  check_restore(2, enabled, sizeof(enabled));

  // An existing per-LED profile must survive a single-color override.
  mock.profile = saved;
  mock.length = sizeof(saved);
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(wooting_rgb_close());
  check_restore(2, saved, sizeof(saved));
}

static void test_write_lengths(void) {
  setup();
  mock.padded = true; // Windows HIDAPI can return the longest report size.
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  uint8_t uniform[WOOTING_LIGHTBAR_LEDS * 3];
  for (size_t i = 0; i < WOOTING_LIGHTBAR_LEDS; ++i) {
    memcpy(uniform + 3 * i, (uint8_t[]){1, 2, 3}, 3);
  }
  assert(!memcmp(mock.report + 15, uniform, sizeof(uniform)));
  assert(wooting_rgb_direct_set_lightbar_colors(uniform));
  assert(mock.writes == 1);
  assert(wooting_rgb_direct_reset_lightbar());
  check_restore(mock.slot, enabled, sizeof(enabled));
  assert(mock.writes == 2 && mock.resets == 0);

  mock.padded = false;
  mock.short_write = true;
  assert(!wooting_rgb_direct_set_lightbar(1, 2, 3));
  mock.short_write = false;
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(wooting_rgb_close());
  assert(mock.writes == 5 && mock.resets == 1);
  check_restore(mock.slot, enabled, sizeof(enabled));
}

static void test_failed_reset(void) {
  setup();
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  mock.short_write = true;
  assert(!wooting_rgb_direct_reset_lightbar());
  mock.short_write = false;

  // A partial restore leaves the live colors unknown. Resend the same frame.
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.writes == 3);
  assert(wooting_rgb_close());
  check_restore(mock.slot, enabled, sizeof(enabled));
}

static void test_profiles(void) {
  setup();
  mock.slot = 4;
  assert(!wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.writes == 0);
  mock.slot = 0;
  mock.profile = malformed;
  mock.length = sizeof(malformed);
  assert(!wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.writes == 0);

  mock.profile = inherited;
  mock.length = sizeof(inherited);
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.writes == 1);
  assert(wooting_rgb_direct_reset_lightbar());
  const uint8_t global[] = {0x08, 1, 0x18, 1};
  check_restore(0, global, sizeof(global));

  mock.profile = disabled;
  mock.length = sizeof(disabled);
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  mock.slot = 2;
  mock.profile = enabled;
  mock.length = sizeof(enabled);
  mock.short_write = true;
  assert(!wooting_rgb_direct_set_lightbar(1, 2, 3));
  const uint8_t dark[] = {0x08, 1, 0x18, 0};
  check_restore(0, dark, sizeof(dark));
  mock.short_write = false;
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.report[4] == 4 && mock.writes == 6);
  assert(wooting_rgb_close());
  check_restore(mock.slot, enabled, sizeof(enabled));
}

static void test_disconnect(void) {
  setup();
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  mock.unplugged = true;
  assert(!wooting_rgb_direct_set_lightbar(3, 2, 1));
  assert(mock.callbacks == 1 && mock.closes == 1);
  assert(!wooting_rgb_kbd_connected());

  mock.unplugged = false;
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.writes == 2); // Reconnecting must invalidate the color cache.
  mock.fail_read = true;
  assert(!wooting_rgb_direct_set_lightbar(3, 2, 1));
  assert(mock.callbacks == 2 && wooting_usb_device_count() == 0);

  mock.fail_read = false;
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  mock.fail_write = true;
  assert(!wooting_rgb_reset_rgb());
  assert(mock.callbacks == 3 && wooting_usb_device_count() == 0);
  assert(mock.closes == 3 && mock.resets == 0);

  assert(!wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.callbacks == 4 && wooting_usb_device_count() == 0);
}

static void test_close_multiple_devices(void) {
  setup();
  devices[0].next = &devices[1];
  mock.fail_second_reset = true;
  assert(wooting_rgb_kbd_connected() && wooting_usb_device_count() == 2);
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(wooting_usb_select_device(1));
  mock.profile = disabled;
  mock.length = sizeof(disabled);
  // An identical color on the second keyboard still needs its own preview.
  assert(wooting_rgb_direct_set_lightbar(1, 2, 3));
  assert(mock.writes == 2 && mock.last_writer == (hid_device *)&devices[1]);

  assert(wooting_usb_select_device(0));
  assert(wooting_rgb_direct_reset_lightbar());
  assert(mock.last_writer == (hid_device *)&devices[0]);
  check_restore(0, enabled, sizeof(enabled));

  // Preserve close's existing success result if at least one reset worked.
  assert(wooting_rgb_close());
  assert(mock.resets == 2 && mock.closes == 2 && mock.writes == 4);
  assert(mock.last_writer == (hid_device *)&devices[1]);
  const uint8_t dark[] = {0x08, 1, 0x18, 0};
  check_restore(0, dark, sizeof(dark));
}

int main(void) {
  test_lightbar_support();
  test_per_led_colors();
  test_write_lengths();
  test_failed_reset();
  test_profiles();
  test_disconnect();
  test_close_multiple_devices();
  puts("Light bar tests passed.");
  return 0;
}
