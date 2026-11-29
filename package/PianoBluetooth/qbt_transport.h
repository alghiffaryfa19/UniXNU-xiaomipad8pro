/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QBT_TRANSPORT_H
#define QBT_TRANSPORT_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct qbt_transport_ops {
    void *context;
    void (*wake)(void *);
    /* Queue power transition on the UART worker; never call back inline. */
    int (*power)(void *, bool);
};
extern volatile uint32_t qbt_transport_activity[4];
extern bool qbt_bt_trace_enabled;
extern bool qbt_bt_wait_baseline;
/* piano-bt-lemask (docs/drivers/bluetooth.md, "LE link ready"): OR LE Data Length Change and LE PHY Update Complete into the host LE event mask; 0 off, 1 on.
 * The boot argument sets it; root may change it through machdep.piano_bt_lemask (applies to the next LE Set Event Mask). */
extern volatile uint32_t qbt_bt_lemask;
/* piano-bt-lerdy (HciH4.h LeReadyAssist): hand the host a no-change LE Data Length Change / PHY Update Complete for an LE link that
 * stalls before GATT; 0 off, 1 on; the boot argument sets it, root may change it through machdep.piano_bt_lerdy. */
extern volatile uint32_t qbt_bt_lerdy;
/* piano-bt-scotypes (HciH4.h H4ScoTypesPatcher): the packet types sent in the host's legacy Setup/Accept Synchronous Connection
 * instead of its own (0 = unchanged); the boot argument sets it, root may change it through machdep.piano_bt_scotypes (next call). */
extern volatile uint32_t qbt_bt_scotypes;
/* piano-bt-esco-hci (HciH4.h H4SyncEnhancer): 1 sends the host's legacy Setup/Accept Synchronous Connection as the enhanced command
 * with HCI data paths 0x00/0x00 and maps the answer back; 0 off (the default). The boot argument sets it; root may change it through
 * machdep.piano_bt_esco_hci (next call). */
extern volatile uint32_t qbt_bt_esco_hci;
/* piano-bt-wbs (HciH4.h H4Wbs): 1 arms the wideband lane's detection — mSBC links (air coding transparent 0x03) and
 * H2-framed 60-byte SCO rx packets counted for the piano-bt-h4-wbs property; 0 off (the default). No byte of either
 * direction depends on it. The boot argument sets it; root may change it through machdep.piano_bt_wbs at run time. */
extern volatile uint32_t qbt_bt_wbs;
/* piano-bt-nvm-bid (docs/drivers/bluetooth.md, "Board NVM"): the board NVM loaded when the controller reports board id 0x0000/0xffff;
 * 0 loads the generic .bin. The boot argument sets it (default 0x2e); root may change it through machdep.piano_bt_nvm_bid, which applies
 * at the next climb of the ladder (a wake from sleep, or a reopen of the serial device by bluetoothd). */
extern volatile uint32_t qbt_bt_nvm_bid;
/* piano-bt-poll-backoff (PianoPollBackoff.h): the longest interval (ms) an idle worker may poll at; 0 keeps the fixed 1 ms. The boot
 * argument sets it; root may change it through machdep.piano_bt_poll_backoff, read at the worker's next turn. */
extern volatile uint32_t qbt_bt_poll_backoff;
/* The worker's poll counters (current interval, wake-ups a second, transitions), published about once a second: read-only
 * machdep.piano_bt_poll_state. */
void qbt_transport_set_poll_state(const char *line);
/* The NVM the last climb loaded (name, size, FNV-1a 32, board id, override): read-only machdep.piano_bt_nvm. */
void qbt_transport_set_nvm(const char *line);
uint64_t qbt_bt_uptime_ms(void);
void qbt_transport_wait_for_baseline(void);
int qbt_transport_init(const struct qbt_transport_ops *);
void qbt_transport_unregister_sysctls(void);
bool qbt_transport_boot_result(int error, const char *firmware, uint32_t baud);
bool qbt_transport_fault(int error, uint32_t baud);
void qbt_transport_fault_finished(void);
void qbt_transport_suspend(bool sleeping, uint32_t baud);
bool qbt_transport_resume(void);
void qbt_transport_starting(void);
bool qbt_transport_take_recovery(void);
bool qbt_transport_attached(void);
uint32_t qbt_transport_receive(const uint8_t *, uint32_t);
uint32_t qbt_transport_tx_pending(void);
uint32_t qbt_transport_tx_take(uint8_t *, uint32_t);
#ifdef __cplusplus
}
#endif
#endif
