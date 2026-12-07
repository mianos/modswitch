#include "BleStatus.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

namespace blestatus {
namespace {

constexpr char TAG[] = "ble";

// Deliberately not 0xB1C0: that is the CAN reader's service, and a phone should
// be able to tell the two apart before connecting.
constexpr uint16_t kSvcUuid    = 0xB2C0;
constexpr uint16_t kStatusUuid = 0xB2C1;
constexpr uint16_t kCmdUuid    = 0xB2C2;
constexpr uint16_t kReplyUuid  = 0xB2C3;

constexpr int kStatusMs = 1000;
constexpr char kDeviceName[] = "modswitch";

StatusFn s_onStatus;
CommandFn s_onCommand;
bool s_connected = false;
bool s_subscribed = false;
uint16_t s_conn = 0;
uint16_t s_statusHandle = 0;
uint16_t s_replyHandle = 0;
uint8_t s_addrType = 0;
uint16_t s_mtu = 23;

char s_cmd[512];
size_t s_cmdLen = 0;

ble_uuid16_t s_svcUuid    = {{BLE_UUID_TYPE_16}, kSvcUuid};
ble_uuid16_t s_statusUuid = {{BLE_UUID_TYPE_16}, kStatusUuid};
ble_uuid16_t s_cmdUuid    = {{BLE_UUID_TYPE_16}, kCmdUuid};
ble_uuid16_t s_replyUuid  = {{BLE_UUID_TYPE_16}, kReplyUuid};

int s_countRc = 999;
unsigned s_events = 0;
unsigned s_access = 0;
int s_addRc = 999;
char s_state[64] = "not started";


int access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt* ctxt, void* arg);

// Filled in at init: the structs have more members than are worth spelling out
// and -Werror counts the omissions.
struct ble_gatt_chr_def s_chrs[4];
struct ble_gatt_svc_def s_svcs[2];

void buildGatt() {
    memset(s_chrs, 0, sizeof s_chrs);
    memset(s_svcs, 0, sizeof s_svcs);

    s_chrs[0].uuid = &s_statusUuid.u;
    s_chrs[0].access_cb = access;
    s_chrs[0].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY;
    s_chrs[0].val_handle = &s_statusHandle;

    s_chrs[1].uuid = &s_cmdUuid.u;
    s_chrs[1].access_cb = access;
    s_chrs[1].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;

    s_chrs[2].uuid = &s_replyUuid.u;
    s_chrs[2].access_cb = access;
    s_chrs[2].flags = BLE_GATT_CHR_F_NOTIFY;
    s_chrs[2].val_handle = &s_replyHandle;

    s_svcs[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    s_svcs[0].uuid = &s_svcUuid.u;
    s_svcs[0].characteristics = s_chrs;
}

void notify(uint16_t handle, const char* data, size_t len) {
    if (!s_connected || handle == 0) return;
    const size_t chunk = s_mtu > 23 ? s_mtu - 3 : 20;
    for (size_t off = 0; off < len; off += chunk) {
        struct os_mbuf* om = ble_hs_mbuf_from_flat(data + off, std::min(chunk, len - off));
        if (om == nullptr) return;
        if (ble_gatts_notify_custom(s_conn, handle, om) != 0) return;
    }
}

int access(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    s_access++;
    const ble_uuid_t* uuid = ctxt->chr->uuid;

    if (ble_uuid_cmp(uuid, &s_statusUuid.u) == 0) {
        if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
        const std::string json = s_onStatus ? s_onStatus() : std::string("{}");
        return os_mbuf_append(ctxt->om, json.data(), json.size()) == 0
                   ? 0
                   : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ble_uuid_cmp(uuid, &s_cmdUuid.u) == 0) {
        if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
        // Chunked by the client: accumulate until a newline ends the command.
        const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (s_cmdLen + len >= sizeof s_cmd) s_cmdLen = 0;
        if (os_mbuf_copydata(ctxt->om, 0, len, s_cmd + s_cmdLen) != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        s_cmdLen += len;
        char* nl = static_cast<char*>(memchr(s_cmd, '\n', s_cmdLen));
        if (nl != nullptr) {
            *nl = '\0';
            std::string reply;
            if (s_onCommand) reply = s_onCommand(std::string(s_cmd));
            s_cmdLen = 0;
            if (!reply.empty()) {
                reply += "\n";
                notify(s_replyHandle, reply.data(), reply.size());
            }
        }
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

void advertise();

int gapEvent(struct ble_gap_event* ev, void*) {
    s_events++;
    switch (ev->type) {
        case BLE_GAP_EVENT_CONNECT:
            snprintf(s_state, sizeof s_state, "ev %u conn %d", s_events, ev->connect.status);
            if (ev->connect.status == 0) {
                s_conn = ev->connect.conn_handle;
                s_connected = true;
                s_mtu = ble_att_mtu(s_conn);
                ESP_LOGI(TAG, "phone connected, mtu %u", static_cast<unsigned>(s_mtu));
            } else {
                advertise();
            }
            return 0;
        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(TAG, "phone disconnected");
            s_connected = false;
            s_subscribed = false;
            s_conn = 0;
            s_cmdLen = 0;
            advertise();
            return 0;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            advertise();
            return 0;
        case BLE_GAP_EVENT_SUBSCRIBE:
            s_subscribed = ev->subscribe.cur_notify != 0;
            return 0;
        case BLE_GAP_EVENT_MTU:
            s_mtu = ev->mtu.value;
            return 0;
        default:
            return 0;
    }
}

void advertise() {
    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &s_svcUuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.name = reinterpret_cast<const uint8_t*>(kDeviceName);
    fields.name_len = sizeof kDeviceName - 1;
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) ESP_LOGW(TAG, "adv fields: %d", rc);

    struct ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(s_addrType, nullptr, BLE_HS_FOREVER, &params, gapEvent, nullptr);
    if (rc != 0) ESP_LOGW(TAG, "adv start: %d", rc);
}

void onSync() {
    // A fresh random address per boot. A public address is stable, and macOS
    // caches the GATT table per address: after a firmware change that adds a
    // service, the central goes on reporting the old, empty one. It also keeps
    // the node from being trackable between rides.
    ble_hs_util_ensure_addr(1);
    ble_addr_t rnd = {};
    if (ble_hs_id_gen_rnd(1, &rnd) == 0) ble_hs_id_set_rnd(rnd.val);
    // prefer_random = 1: otherwise the host answers with the public address
    // and the random one we just set is ignored.
    ble_hs_id_infer_auto(1, &s_addrType);
    if (ble_svc_gap_device_name_set(kDeviceName) != 0) ESP_LOGW(TAG, "device name");
    snprintf(s_state, sizeof s_state, "synced, count %d add %d, addrc %d",
             s_countRc, s_addRc, s_addrType);
    advertise();
    ESP_LOGI(TAG, "advertising as %s, service 0x%04X", kDeviceName, kSvcUuid);
}

void hostTask(void*) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void statusTask(void*) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kStatusMs));
        if (!s_connected || !s_subscribed || !s_onStatus) continue;
        const std::string json = s_onStatus();
        notify(s_statusHandle, json.data(), json.size());
    }
}

}  // namespace

void init(StatusFn onStatus, CommandFn onCommand) {
    s_onStatus = std::move(onStatus);
    s_onCommand = std::move(onCommand);
    buildGatt();
    nimble_port_init();

    // Registered here, before the host task starts. Adding services from the
    // sync callback is too late: the host has already started its GATT server,
    // so count_cfg and add_svcs both return success and the attributes never
    // reach the table the client reads. The symptom is a peripheral that
    // advertises, connects and shows only 0x1800/0x1801.
    ble_svc_gap_init();
    ble_svc_gatt_init();
    s_countRc = ble_gatts_count_cfg(s_svcs);
    s_addRc = ble_gatts_add_svcs(s_svcs);
    ble_hs_cfg.sync_cb = onSync;
    nimble_port_freertos_init(hostTask);
}

void start() { xTaskCreate(statusTask, "ble_status", 4096, nullptr, 3, nullptr); }

const char* stateText() {
    int chrs = 0;
    for (int i = 0; i < 4; i++) if (s_chrs[i].uuid != nullptr) chrs++;
    const unsigned svc = (s_svcs[0].uuid != nullptr) ? s_svcs[0].uuid->type : 0;
    if (s_addRc == 999) {
        snprintf(s_state, sizeof s_state, "not started");
    } else if (s_addRc != 0) {
        snprintf(s_state, sizeof s_state, "registration failed (%d)", s_addRc);
    } else {
        snprintf(s_state, sizeof s_state, "%s, mtu %u, %d characteristic(s)",
                 s_connected ? "connected" : "advertising", s_mtu, chrs);
    }
    (void)svc;
    return s_state;
}

}  // namespace blestatus
