/*
 * MIT License with Commons Clause
 *
 * Copyright (c) 2026 Jeff Curless
 *
 * Required Notice: Copyright (c) 2026 Jeff Curless.
 *
 * This software is licensed under the MIT License, subject to the Commons Clause
 * License Condition v1.0. You may use, copy, modify, and distribute this software,
 * but you may not sell the software itself, offer it as a paid service, or use it
 * in a product or service whose value derives substantially from the software
 * without prior written permission from the copyright holder.
 */

#ifndef KERNEL_BLUETOOTH_H
#define KERNEL_BLUETOOTH_H

#ifdef PICOOS_BT_ENABLE

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BT_STATE_OFF      = 0,  /* BT radio not yet powered on (HCI not up) */
    BT_STATE_IDLE     = 1,  /* radio up, no active scan                 */
    BT_STATE_SCANNING = 2,  /* classic inquiry + BLE scan in progress   */
    BT_STATE_ERROR    = 3,  /* initialization or scan failed            */
} bt_state_t;

typedef enum {
    BT_DEVTYPE_CLASSIC = 0, /* Bluetooth Classic (BR/EDR)               */
    BT_DEVTYPE_BLE     = 1, /* Bluetooth Low Energy                     */
} bt_devtype_t;

/* Major device class derived from the Bluetooth Class of Device field.
 * BLE devices are always BT_CLASS_UNKNOWN (no CoD in ADV packets). */
typedef enum {
    BT_CLASS_UNKNOWN    = 0,
    BT_CLASS_COMPUTER   = 1,
    BT_CLASS_PHONE      = 2,
    BT_CLASS_NETWORK    = 3,
    BT_CLASS_AUDIO      = 4,
    BT_CLASS_PERIPHERAL = 5,
    BT_CLASS_IMAGING    = 6,
    BT_CLASS_WEARABLE   = 7,
    BT_CLASS_TOY        = 8,
    BT_CLASS_HEALTH     = 9,
    BT_CLASS_OTHER      = 10,
} bt_devclass_t;

#define BT_MAX_SCAN_RESULTS 20
#define BT_ADDR_LEN          6
#define BT_NAME_LEN         32

/* Sentinel values used when a field was not present in the advertising data. */
#define BT_RSSI_UNKNOWN      ((int8_t) -127)  /* controller gave no RSSI */
#define BT_TX_POWER_UNKNOWN  ((int8_t)  127)
#define BT_FLAGS_NONE        ((uint8_t) 0xFFu)
#define BT_COMPANY_NONE      ((uint16_t)0xFFFFu)
#define BT_SERVICE_NONE      ((uint16_t)0x0000u)  /* 0x0000 is not a valid BT UUID */
#define BT_UUID32_NONE       ((uint32_t)0u)
#define BT_APPEARANCE_NONE   ((uint16_t)0x0000u)  /* 0x0000 is "Unknown"        */
#define BT_ADDR_TYPE_NONE    ((uint8_t) 0xFFu)    /* Classic: no LE addr type   */
#define BT_ADV_TYPE_NONE     ((uint8_t) 0xFFu)    /* Classic, or only a scan rsp */
#define BT_DID_NONE          ((uint16_t)0x0000u)  /* did_source: no Device ID   */

/* addr_type: the HCI LE address type.  A random address is one of three
 * kinds, given by the top two bits of addr[5]: 11 static, 01 resolvable
 * private (rotates, as phones do), 00 non-resolvable private. */
#define BT_ADDR_PUBLIC       0u
#define BT_ADDR_RANDOM       1u

/* adv_type: the HCI LE advertising event type of the device's
 * advertisements (scan responses do not set it). */
#define BT_ADV_IND           0u     /* connectable, scannable             */
#define BT_ADV_DIRECT_IND    1u     /* connectable, directed at one peer  */
#define BT_ADV_SCAN_IND      2u     /* scannable, not connectable         */
#define BT_ADV_NONCONN_IND   3u     /* neither: beacons                   */

/* did_source: who assigned did_vendor (Device ID profile). */
#define BT_DID_SRC_BT_SIG    1u     /* a Bluetooth SIG company ID         */
#define BT_DID_SRC_USB_IF    2u     /* a USB vendor ID                    */

#define BT_SVC_DATA_LEN     16      /* Service Data bytes kept after the UUID */
#define BT_MFR_DATA_LEN     24      /* Manufacturer bytes kept after the ID:
                                     * enough for a whole iBeacon (23)      */

/* The byte arrays svc_data[] and mfr_data[] are valid up to their _len. */
typedef struct {
    uint8_t       addr[BT_ADDR_LEN];  /* LSB first: addr[5] is printed first */
    char          name[BT_NAME_LEN];
    int8_t        rssi;
    bt_devtype_t  type;
    bt_devclass_t dev_class;
    uint32_t      class_of_device;  /* raw 24-bit CoD; 0 for BLE devices      */
    int8_t        tx_power;         /* TX Power Level dBm (AD 0x0A)            */
    uint8_t       flags;            /* AD Flags byte (AD 0x01)                 */
    uint16_t      company_id;       /* Manufacturer company ID (AD 0xFF)       */
    uint16_t      service_uuid;     /* First 16-bit service UUID (AD 0x02/03)  */
    uint8_t       addr_type;        /* BLE: BT_ADDR_PUBLIC / BT_ADDR_RANDOM    */
    uint8_t       adv_type;         /* BLE: BT_ADV_* (HCI event type)          */
    uint16_t      appearance;       /* GAP Appearance (AD 0x19)                */
    uint32_t      uuid32;           /* First 32-bit service UUID, or the top
                                     * 32 bits of a 128-bit one (AD 0x04-07)  */
    uint16_t      pkt_count;        /* reports heard this window (or scan)     */
    uint16_t      svc_data_uuid;    /* Service Data UUID (AD 0x16)             */
    uint8_t       svc_data_len;
    uint8_t       mfr_data_len;
    uint8_t       svc_data[BT_SVC_DATA_LEN];
    uint8_t       mfr_data[BT_MFR_DATA_LEN];  /* after the company ID       */
    uint16_t      did_source;       /* Classic EIR Device ID: BT_DID_SRC_*     */
    uint16_t      did_vendor;
    uint16_t      did_product;
    uint16_t      did_version;
} bt_scan_result_t;

/* Start Bluetooth, after wifi_init().  Called once by main().  The radio comes
 * up a little later: until then the state is BT_STATE_OFF. */
void          bt_init(void);
bt_state_t    bt_get_state(void);
/* Start a one-shot scan of about 6.4 s, plus up to 8 s if names of Classic
 * devices are still missing then.  Returns at once; poll bt_scan_is_done().  0, or -1 if the radio is off, a
 * scan is running or a driver has the radio (bt_claim()).  The BLE half goes on after that, until bt_scan_stop(). */
int           bt_scan(void);
/* 1 once the last bt_scan() has finished, else 0. */
int           bt_scan_is_done(void);
/* Copy up to `max` scan results into the caller's `buf`.  Returns the number
 * copied (0..max) or -1 on a bad argument.  Safe to call while a scan runs. */
int           bt_copy_scan_results(bt_scan_result_t *buf, int max);
/* Deprecated: returns the live kernel buffer with no lock, so entries can be
 * torn while a scan is running.  Use bt_copy_scan_results() instead. */
int           bt_get_scan_results(const bt_scan_result_t **out, int *out_count);
/* A name for the class, e.g. "phone"; "unknown" if there is none. */
const char   *bt_devclass_str(bt_devclass_t cls);

/* --- Continuous scanning --------------------------------------------------
 *
 * bt_scan_start() keeps BLE active scanning on continuously (100% duty) and
 * runs a Classic inquiry of BT_INQUIRY_LEN x 1.28 s at the start of every
 * BT_INQUIRY_PERIOD_MS, until bt_scan_stop().  Every BT_WINDOW_MS the list of
 * every device heard in that window is handed to the subscriber by swapping
 * buffers (see kernel/scanbuf.h), not by copying.
 *
 * Why the inquiry is duty-cycled: the controller shares one radio between
 * inquiry and LE scanning, and back-to-back inquiry left BLE devices missing
 * from about half the windows.  The cost is that a Classic device shows up
 * only in the windows during an inquiry, so an app that tracks presence
 * should treat a Classic device as present for BT_INQUIRY_PERIOD_MS after it
 * was last heard (a BLE device: a window or two).
 *
 * Names: Classic names come from a remote name request, sent once per device
 * per session.  The controller answers one request at a time, so devices
 * found while one is outstanding are queued and asked in turn.  BLE scanning
 * is active, so BLE names come from advertising data or the scan response.
 * Both are kept in a small kernel cache, so a device keeps its name in later
 * windows.  A name request that fails is not retried until the next
 * bt_scan_start().
 *
 * Receiving windows works exactly like wifi_scan_start() (see wifi.h):
 * bt_scan_start(NULL, NULL) + bt_scan_wait() in your own thread, or
 * bt_scan_start(cb, ctx) and a "bt-listen" thread in your process calls
 * cb(list, ctx) once per window.  One subscriber at a time; continuous mode
 * and one-shot bt_scan() exclude each other; if the subscriber's process
 * exits, scanning stops on its own.
 * ------------------------------------------------------------------------- */
#define BT_WINDOW_MS         1000u
#define BT_INQUIRY_LEN       2u      /* Classic inquiry length, 1.28 s units:
                                      * 2 covers both inquiry trains        */
#define BT_INQUIRY_PERIOD_MS 10240u  /* start an inquiry this often         */

/* Error codes for the continuous-scan API (bt_scan() and
 * bt_copy_scan_results() keep returning -1). */
#define BT_ERR_ARG       (-1)   /* bad argument                           */
#define BT_ERR_BUSY      (-2)   /* a scan or subscriber is already active */
#define BT_ERR_NOTREADY  (-3)   /* radio off or HCI not up yet            */
#define BT_ERR_NOMEM     (-4)   /* could not create the listener thread   */
#define BT_ERR_STOPPED   (-5)   /* continuous scanning is not running     */

typedef struct {
    uint32_t         seq;        /* window number, 1, 2, 3, ...          */
    uint32_t         dropped;    /* total windows lost to a slow reader  */
    uint32_t         window_ms;  /* how long this window lasted          */
    int              count;      /* valid entries in items[]             */
    bt_scan_result_t items[BT_MAX_SCAN_RESULTS];  /* one per address     */
} bt_scan_list_t;

typedef void (*bt_scan_cb_t)(const bt_scan_list_t *list, void *ctx);

/* 0, BT_ERR_BUSY (also while a driver has the radio, see bt_claim()),
 * BT_ERR_NOTREADY or BT_ERR_NOMEM. */
int           bt_scan_start(bt_scan_cb_t cb, void *ctx);
/* Stop scanning: ends continuous mode and wakes the subscriber, or cuts a
 * one-shot bt_scan() short (and turns off the BLE scan it leaves running).
 * Safe to call when nothing is running. */
void          bt_scan_stop(void);
/* Block until the next window and point *list at it.  The list is yours
 * until your next bt_scan_wait().  0, BT_ERR_STOPPED or BT_ERR_ARG. */
int           bt_scan_wait(const bt_scan_list_t **list);
bool          bt_scan_running(void);

/* --- Power -----------------------------------------------------------------
 *
 * bt_power(false) stops any scan, takes the radio back from whoever claimed
 * it, closes every connection and turns Bluetooth off.  bt_power(true) turns
 * it on again.  Both return at once: 0, BT_ERR_NOTREADY (Bluetooth never
 * started) or, for true, BT_ERR_BUSY while it is still going down: usually
 * 0.2 s, but up to 3 s if a device is being asked for its name.  The state is
 * BT_STATE_OFF from bt_power(false) until the radio is up again.  Settings made before the radio was
 * first powered on are kept.  WiFi, which shares the chip, is not affected.
 * ------------------------------------------------------------------------- */
int           bt_power(bool on);

/* --- For a project's own Bluetooth driver ------------------------------------
 *
 * picoOS scans.  A project that connects to devices brings its own driver,
 * which uses BTstack directly: see "Extending WiFi and Bluetooth" in
 * docs/project-submodule.md.
 *
 * picoos_bt_setup — define it in your project to set up BTstack's protocols
 * and profiles (l2cap_init(), sm_init(), ...) and add event handlers.  picoOS
 * calls it once, during boot, after BTstack is initialised and before the
 * radio is powered on.  The scheduler does not run yet: do not sleep or take
 * a lock.  picoOS's own does nothing.
 *
 * bt_claim — keep the radio's inquiry and LE scan for yourself, while you look
 * for a device.  bt_scan() and bt_scan_start() then refuse, and picoOS ignores
 * scan results.  who is a string that stays valid; users see it.  0 (also if
 * you have it already), BT_ERR_NOTREADY, BT_ERR_BUSY (a scan is running or
 * another driver has it) or BT_ERR_ARG.
 *
 * bt_release — give it back.  Does nothing if `who` does not have it.
 * bt_power(false) takes it back too.  A driver must then not start another
 * inquiry or scan: check bt_claimed_by() before one, and start afresh when
 * BTstack reports HCI_STATE_WORKING again.
 *
 * Call bt_claim() and bt_release() between wifi_lwip_begin() and
 * wifi_lwip_end(), or from a BTstack callback.
 *
 * bt_claimed_by — who has it, or NULL.  Call it from anywhere.
 * ------------------------------------------------------------------------- */
void          picoos_bt_setup(void);
int           bt_claim(const char *who);
void          bt_release(const char *who);
const char   *bt_claimed_by(void);

/* Argument of IOCTL_BT_GET_RESULTS (/dev/bluetooth, see dev.h). */
typedef struct {
    bt_scan_result_t *buf;      /* room for max results        */
    int               max;
    int               count;    /* set to how many were copied */
} bt_results_arg_t;

/* Kernel internal: /dev/bluetooth, called by dev.c. */
int           bt_dev_open(void);
int           bt_dev_ioctl(uint32_t cmd, void *arg);

/* Kernel internal: called by the wifi-poll thread every 10 ms to publish
 * windows, restart inquiry, finish bt_power(false), and end a one-shot scan whose names do not come.  Apps do not call this. */
void          bt_scan_poll(void);

/* --- Host / LSP stubs ---------------------------------------------------- */
#ifndef __arm__

typedef uint8_t bd_addr_t[6];

typedef struct {
    void (*callback)(uint8_t pkt_type, uint16_t chan, uint8_t *pkt, uint16_t size);
} btstack_packet_callback_registration_t;

typedef struct { uint8_t *data; uint8_t len; uint8_t pos; } ad_context_t;

static inline bool btstack_cyw43_init(void *ctx)   { (void)ctx; return true; }
static inline int  hci_power_control(int m)        { (void)m; return 0; }
static inline int  hci_get_state(void)             { return 0; }
#define INQUIRY_MODE_RSSI_AND_EIR 2
static inline void hci_set_inquiry_mode(int m)     { (void)m; }
static inline void hci_add_event_handler(btstack_packet_callback_registration_t *r) { (void)r; }
static inline int  gap_inquiry_start(uint8_t d)    { (void)d; return 0; }
static inline void gap_set_page_timeout(uint16_t t) { (void)t; }
static inline int  gap_inquiry_stop(void)          { return 0; }
static inline void gap_set_scan_parameters(uint8_t t, uint16_t i, uint16_t w)
    { (void)t; (void)i; (void)w; }
static inline void gap_start_scan(void)            {}
static inline void gap_set_scan_duplicate_filter(bool e) { (void)e; }
static inline void gap_stop_scan(void)             {}
static inline int  gap_remote_name_request(const bd_addr_t a, uint8_t m, uint16_t c)
    { (void)a; (void)m; (void)c; return 0; }

/* HCI / GAP event codes used in bluetooth.c */
#define HCI_POWER_OFF                            0
#define HCI_POWER_ON                             1
#define HCI_STATE_OFF                            0
#define HCI_STATE_WORKING                        2
#define HCI_STATE_HALTING                        3
#define BTSTACK_EVENT_STATE                      0x60
#define HCI_EVENT_INQUIRY_COMPLETE               0x01
#define HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE   0x07
#define GAP_EVENT_INQUIRY_RESULT                 0xF2
#define GAP_EVENT_INQUIRY_COMPLETE               0xF3
#define GAP_EVENT_ADVERTISING_REPORT             0xF4

/* Packet type sentinel */
#define HCI_EVENT_PACKET                         0x04

/* Stub event field getters */
static inline uint8_t hci_event_packet_get_type(const uint8_t *p) { (void)p; return 0; }
static inline void gap_event_inquiry_result_get_bd_addr(const uint8_t *p, bd_addr_t a)
    { (void)p; (void)a; }
static inline uint32_t gap_event_inquiry_result_get_class_of_device(const uint8_t *p) { (void)p; return 0; }
static inline bool gap_event_inquiry_result_get_rssi_available(const uint8_t *p) { (void)p; return false; }
static inline int8_t gap_event_inquiry_result_get_rssi(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_inquiry_result_get_page_scan_repetition_mode(const uint8_t *p) { (void)p; return 0; }
static inline uint16_t gap_event_inquiry_result_get_clock_offset(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_inquiry_result_get_device_id_available(const uint8_t *p) { (void)p; return 0; }
static inline uint16_t gap_event_inquiry_result_get_device_id_vendor_id_source(const uint8_t *p) { (void)p; return 0; }
static inline uint16_t gap_event_inquiry_result_get_device_id_vendor_id(const uint8_t *p) { (void)p; return 0; }
static inline uint16_t gap_event_inquiry_result_get_device_id_product_id(const uint8_t *p) { (void)p; return 0; }
static inline uint16_t gap_event_inquiry_result_get_device_id_version(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_inquiry_result_get_name_available(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_inquiry_result_get_name_len(const uint8_t *p) { (void)p; return 0; }
static inline const uint8_t *gap_event_inquiry_result_get_name(const uint8_t *p) { (void)p; return (const uint8_t *)""; }
static inline void hci_event_remote_name_request_complete_get_bd_addr(const uint8_t *p, bd_addr_t a)
    { (void)p; (void)a; }
static inline const uint8_t *hci_event_remote_name_request_complete_get_remote_name(const uint8_t *p) { (void)p; return (const uint8_t *)""; }
static inline uint8_t hci_event_remote_name_request_complete_get_status(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t btstack_event_state_get_state(const uint8_t *p) { (void)p; return 0; }
static inline void gap_event_advertising_report_get_address(const uint8_t *p, bd_addr_t a)
    { (void)p; (void)a; }
static inline int8_t gap_event_advertising_report_get_rssi(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_advertising_report_get_advertising_event_type(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_advertising_report_get_address_type(const uint8_t *p) { (void)p; return 0; }
static inline uint8_t gap_event_advertising_report_get_data_length(const uint8_t *p) { (void)p; return 0; }
static inline const uint8_t *gap_event_advertising_report_get_data(const uint8_t *p) { (void)p; return NULL; }

/* AD data iterator stubs */
static inline void ad_iterator_init(ad_context_t *ctx, uint8_t len, const uint8_t *data)
    { (void)ctx; (void)len; (void)data; }
static inline int  ad_iterator_has_more(const ad_context_t *ctx) { (void)ctx; return 0; }
static inline void ad_iterator_next(ad_context_t *ctx) { (void)ctx; }
static inline uint8_t ad_iterator_get_data_type(const ad_context_t *ctx) { (void)ctx; return 0; }
static inline uint8_t ad_iterator_get_data_len(const ad_context_t *ctx) { (void)ctx; return 0; }
static inline const uint8_t *ad_iterator_get_data(const ad_context_t *ctx) { (void)ctx; return NULL; }

static inline int  bd_addr_cmp(const bd_addr_t a, const bd_addr_t b) { (void)a; (void)b; return 0; }
static inline void bd_addr_copy(bd_addr_t dst, const bd_addr_t src) { (void)dst; (void)src; }
static inline void reverse_bd_addr(const bd_addr_t src, bd_addr_t dst) { (void)src; (void)dst; }

/* Async context stub (only used in bt_init -> btstack_cyw43_init) */
typedef struct { int dummy; } async_context_t;
static inline async_context_t *cyw43_arch_async_context(void) { return NULL; }

#endif /* !__arm__ */

#endif /* PICOOS_BT_ENABLE */
#endif /* KERNEL_BLUETOOTH_H */
