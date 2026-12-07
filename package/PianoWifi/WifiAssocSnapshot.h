// SPDX-License-Identifier: BSD-2-Clause-Patent
// The small, private kernel boundary used by PianoWifi's apple80211 front end.
// It carries only the station's already-established association state; SSID and
// addresses are copied into the request answer and never logged or persisted.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_WIFI_ASSOC_SNAPSHOT_VERSION 5u
#define PIANO_WIFI_ASSOC_SSID_MAX 32u
#define PIANO_WIFI_ASSOC_RSN_MAX 64u

struct piano_wifi_assoc_snapshot {
  uint32_t version;
  uint8_t power;
  uint8_t associated;
  uint8_t authorized;
  uint8_t state;       // Apple80211 STATE: 0 INIT, 3 ASSOC, 4 RUN
  uint8_t ssid_length;
  uint8_t ssid[PIANO_WIFI_ASSOC_SSID_MAX];
  uint8_t bssid[6];
  uint16_t channel;
  uint32_t frequency_mhz;
  int32_t rssi_dbm;
  int32_t noise_dbm;
  uint32_t rate_mbps;
  uint8_t auth_type;  // 1=open, 2=WPA2-PSK
  uint8_t cipher;     // 0=open, 4=CCMP-128
  uint8_t op_mode;    // 1=station
  uint8_t reserved;   // wifi-gap: the association's PHY kind (WifiHtVht.h PhyKind: 0 legacy, 1 HT, 2 VHT); zero before wifi-gap
  uint32_t associate_result;
  uint32_t user_stop;  // public link hidden during user stop/replacement; local leave is voluntary
  uint32_t join_generation;  // accepted SET20 serial, zero for kernel-only diagnostic joins
  uint16_t capability; // the selected BSS's advertised capability field
  uint16_t channel_width_mhz;  // v4 (20261201-wifi-160): the link's negotiated width, 20/40/80/160 (the Apple80211 CHANNEL
                               // answer's width bit and the width comparison read it; zero before the join chose one)
  uint8_t rsn_length;
  uint8_t rsn[PIANO_WIFI_ASSOC_RSN_MAX]; // whole RSN IE of the selected BSS
  uint16_t disconnect_reason; // IEEE 802.11 reason for an involuntary loss, zero when absent
};

// Returns 0 and fills a current-version snapshot. The function is safe before the
// station starts and reports power off/idle in that case.
// Version the symbol as well as the record so a mixed kext pair cannot write
// the larger snapshot into an older front end's buffer.
int piano_wifi_assoc_snapshot_v5(struct piano_wifi_assoc_snapshot *out);

// wifi6-he (opt-in piano-wifi-he): the radio's own HE capability as eight words — the MAC capability word and its extension,
// the three PHY capability words, then the MCS supports of the 2.4 and 5 GHz bands (the service-ready-ext event's MAC/PHY
// capabilities entry, WifiWmi.h WmiHeCaps). Returns 1 and fills `out` (9 words: version 1 first is the caller's), 0 when the
// radio has no HE capability words (the argument off means the front end answers GET 570 exactly as before wifi6-he).
#define PIANO_WIFI_ASSOC_HE_CAP_WORDS 8u
int piano_wifi_assoc_he_capability_v1(uint32_t *out);   // out has room for PIANO_WIFI_ASSOC_HE_CAP_WORDS

// How many times the published snapshot has changed (a publish whose record differs from the stored one; the radio kext's
// publish runs on its ladder's thread). A waiter takes the serial, sleeps on piano_wifi_assoc_snapshot_wait, and knows a
// change happened without polling the record.
uint32_t piano_wifi_assoc_snapshot_serial(void);
// Sleeps until the serial moves past `serial` (the record changed) or `ms` pass. Returns 1 when it moved, 0 when the
// deadline ended (and when no radio kext with the wake is loaded). The front end's association-outcome wait sleeps on this
// instead of stepping 20 ms.
int piano_wifi_assoc_snapshot_wait(uint32_t serial, uint32_t ms);

// 1 while the radio can scan and join (a pass reached level 7, the chip is up and the user power is ON), else 0: the front end
// posts it to airportd as DRIVER_AVAILABLE (BSD event 55).
int piano_wifi_assoc_radio_usable(void);
// Zero while stopping or parked. The token changes when scan results from a
// physical radio pass have been discarded.
uint64_t piano_wifi_assoc_scan_epoch(void);

struct piano_wifi_scan_status {
  uint64_t epoch;      // zero while power is unavailable
  uint64_t settled;    // last request resolved, including failures
  uint64_t published;  // latest committed publication to notify in this epoch
};
// A nonzero return is a ticket in the supplied epoch. Zero serves the
// current cache (cooldown or unavailable radio). These never wait for WMI.
uint64_t piano_wifi_assoc_request_scan(uint64_t epoch);
void piano_wifi_assoc_scan_status(struct piano_wifi_scan_status *out);
// Hold the join and power gates across the cache event. Pair a successful
// begin with end before taking any front-end locks.
int piano_wifi_assoc_scan_notice_begin(uint64_t epoch, uint64_t publication);
void piano_wifi_assoc_scan_notice_end(void);

enum piano_wifi_availability_phase { kWifiAvailTransition, kWifiAvailParked, kWifiAvailUsable, kWifiAvailUnusable };
struct piano_wifi_availability {
  enum piano_wifi_availability_phase phase;
  uint32_t stop_serial;
};
// Returns 1 once the intent lock exists and holds it through the event-55
// post. Pair each successful begin with end on the same thread.
int piano_wifi_assoc_availability_begin(struct piano_wifi_availability *out);
void piano_wifi_assoc_availability_end(void);

enum { PIANO_WIFI_USER_OFF = 0, PIANO_WIFI_USER_ON = 1, PIANO_WIFI_USER_LEAVE = 2 };
// Leave and ON publish intent. OFF waits for bounded hardware confirmation
// from the radio worker, which owns WMI, DMA and physical power.
int piano_wifi_user_control(uint32_t operation);

#ifdef __cplusplus
}
#endif
