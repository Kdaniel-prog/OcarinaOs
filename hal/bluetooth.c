/*
 * hal/bluetooth.c — OcarinaOs Bluetooth HAL implementation
 *
 * Stub implementation — replace internals with real HCI calls.
 *
 * Stub behaviour:
 *   bt_scan()  → returns 3 fake devices so the wizard UI is testable
 *   bt_pair()  → always succeeds (returns 0)
 *   everything else → no-op / sensible defaults
 *
 * To port to real hardware:
 *   1. bt_init()  — reset USB/PCI HCI controller, send HCI_Reset command,
 *                   wait for Command_Complete event.
 *   2. bt_scan()  — send HCI_Inquiry (classic) and/or HCI_LE_Set_Scan_Enable,
 *                   collect Inquiry_Result / LE_Advertising_Report events,
 *                   resolve device names via HCI_Remote_Name_Request.
 *   3. bt_pair()  — initiate SSP (classic) or SMP (LE) handshake,
 *                   store link key / LTK in your bond store.
 *   4. Keep function signatures identical — setup_wizard.c won't change.
 */

#include "bluetooth.h"
#include "serial.h"   /* serial_puts() for debug output */

/* ── Internal state ─────────────────────────────────────────────────────── */
static bt_state_t g_bt_state = BT_OFF;

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void bt_scopy(char *d, const char *s, int max){
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]=0;
}
static int bt_streq(const char *a, const char *b){
    while(*a&&*b){if(*a!=*b)return 0;a++;b++;} return *a==*b;
}

/* ════════════════════════════════════════════════════════════════════════════
 * Public API
 * ════════════════════════════════════════════════════════════════════════════ */

int bt_init(void){
    serial_puts("[BT] init\n");
    /*
     * TODO: detect USB dongle or on-board HCI via PCI/USB enumeration.
     *       Send HCI_Reset, wait for HCI_Command_Complete.
     *       Set local name: HCI_Write_Local_Name.
     *       Enable page/inquiry scan if you want to be discoverable.
     */
    g_bt_state = BT_ON;
    return 0;   /* stub always succeeds */
}

int bt_scan(bt_dev_t *out, int max){
    serial_puts("[BT] scan\n");
    if(!out || max<=0) return 0;

    g_bt_state = BT_SCANNING;

    /*
     * TODO: HCI_Inquiry with LAP=0x9E8B33 (GIAC), duration ~5 s.
     *       For each Inquiry_Result event, fire HCI_Remote_Name_Request.
     *       Also run HCI_LE_Set_Scan_Enable to catch BLE peripherals.
     *       Populate `out` from the collected results.
     *
     * Stub returns four hard-coded devices for UI testing.
     */
    static const bt_dev_t stub_devs[] = {
        { "Sony WH-1000XM5",  "11:22:33:44:55:01", "Headphones", 0, -55 },
        { "Logitech MX Keys", "11:22:33:44:55:02", "Keyboard",   0, -62 },
        { "MX Anywhere 3",    "11:22:33:44:55:03", "Mouse",      0, -68 },
        { "iPhone 15 Pro",    "11:22:33:44:55:04", "Phone",      0, -74 },
    };

    int n = (int)(sizeof(stub_devs)/sizeof(stub_devs[0]));
    if(n > max) n = max;
    for(int i=0;i<n;i++) out[i] = stub_devs[i];

    g_bt_state = BT_ON;
    return n;
}

int bt_pair(const char *addr){
    serial_puts("[BT] pair -> ");
    serial_puts(addr);
    serial_puts("\n");

    g_bt_state = BT_PAIRING;

    /*
     * TODO: For BT Classic — HCI_Authentication_Requested, handle
     *         IO_Capability_Request, User_Confirmation_Request (SSP).
     *       For BT LE — SMP Pairing_Request / Pairing_Response exchange,
     *         derive and store the LTK.
     *       Persist bond to non-volatile store on success.
     */
    (void)addr;

    g_bt_state = BT_ON;
    return 0;   /* stub always succeeds */
}

int bt_unpair(const char *addr){
    serial_puts("[BT] unpair -> ");
    serial_puts(addr);
    serial_puts("\n");
    /*
     * TODO: remove link key / LTK from bond store,
     *       send HCI_Delete_Stored_Link_Key if needed.
     */
    (void)addr;
    return 0;
}

bt_state_t bt_status(void){
    return g_bt_state;
}