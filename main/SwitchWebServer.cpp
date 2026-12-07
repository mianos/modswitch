#include "BleStatus.h"
#include "SwitchWebServer.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <ctime>
#include <string>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "Config.h"
#include "NodeState.h"
#include "Settings.h"

namespace {

constexpr const char* TAG = "switchweb";

// /config and /output bodies are tiny. Bound the input so a hostile
// Content-Length cannot trigger a huge std::string allocation; /firmware has
// its own bound, the OTA partition size.
constexpr size_t kMaxJsonBodyBytes = 4 * 1024;

std::string read_request_body(httpd_req_t* req) {
    std::string body;
    body.reserve(req->content_len);
    char buf[256];
    int remaining = req->content_len;
    while (remaining > 0) {
        int got = httpd_req_recv(req, buf, std::min<int>(remaining, (int)sizeof(buf)));
        if (got <= 0) break;
        body.append(buf, got);
        remaining -= got;
    }
    return body;
}

esp_err_t send_json(httpd_req_t* req, const JsonWrapper& json) {
    httpd_resp_set_type(req, "application/json");
    std::string out = json.ToString();
    return httpd_resp_sendstr(req, out.c_str());
}

// Local time, or "unknown" until the master has pushed a clock over RS485.
// Saying "unknown" matters: this node has no RTC and no network, so the
// alternative is presenting 1970 as though it were a fact.
std::string wallTimeString(uint32_t epoch) {
    if (epoch == 0) return "unknown";
    const time_t t = (time_t)epoch;
    struct tm lt;
    localtime_r(&t, &lt);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &lt);
    return std::string(buf);
}

std::string uptimeString() {
    uint32_t s = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    uint32_t d = s / 86400; s %= 86400;
    uint32_t h = s / 3600;  s %= 3600;
    return std::to_string(d) + "d " + std::to_string(h) + "h " +
           std::to_string(s / 60) + "m";
}

}  // namespace

SwitchWebServer::SwitchWebServer(WifiWebContext* ctx, Settings& settings)
    : WifiWebServer(ctx), settings_(settings) {}

// The shared base already emits a numeric "uptime" and a "time", so this adds
// the human uptime under its own key and qualifies the base's clock rather than
// duplicating either. time_set matters here: this node has no RTC and no
// network, so the base's "time" is 1970 until the master pushes a clock down
// the RS485 pair, and nothing else would say so.
void SwitchWebServer::populate_healthz_fields(WebContext*, JsonWrapper& json) {
    json.AddItem("up",        uptimeString());
    json.AddItem("heap_free", (int)esp_get_free_heap_size());
    json.AddItem("tripped",   node::tripped());
    json.AddItem("time_set",  node::timeSet());
}

esp_err_t SwitchWebServer::start() {
    esp_err_t err = WebServer::start();
    if (err != ESP_OK) return err;

    struct Route {
        const char*   uri;
        httpd_method_t method;
        esp_err_t (*handler)(httpd_req_t*);
    };
    static const std::array<Route, 7> routes = {{
        {"/firmware",  HTTP_POST, firmware_post_handler},
        {"/firmware",  HTTP_GET,  firmware_get_handler},
        {"/config",    HTTP_GET,  config_get_handler},
        {"/config",    HTTP_POST, config_post_handler},
        {"/status",    HTTP_GET,  status_get_handler},
        {"/output",    HTTP_POST, output_post_handler},
        {"/uart_test", HTTP_POST, uart_test_post_handler},
    }};

    for (const Route& r : routes) {
        httpd_uri_t uri = {
            .uri      = r.uri,
            .method   = r.method,
            .handler  = r.handler,
            .user_ctx = this,
        };
        esp_err_t e = httpd_register_uri_handler(server, &uri);
        if (e != ESP_OK) ESP_LOGE(TAG, "register %s: %s", r.uri, esp_err_to_name(e));
    }
    return ESP_OK;
}

// POST /firmware — raw .bin body into the inactive OTA slot, then reboot.
//
// The image comes up pending-verify; main.cpp confirms it once it has an IP,
// and the bootloader rolls back to this image if it never does. That rollback
// is the safety net that keeps a bad update from needing a serial cable.
esp_err_t SwitchWebServer::firmware_post_handler(httpd_req_t* req) {
    if (req->content_len <= 0) return sendJsonError(req, 400, "Content-Length required");

    const esp_partition_t* target = esp_ota_get_next_update_partition(nullptr);
    if (target == nullptr) return sendJsonError(req, 500, "no OTA partition available");
    if (req->content_len > (int)target->size) {
        return sendJsonError(req, 413, "image larger than OTA partition");
    }
    ESP_LOGW(TAG, "OTA: writing %d bytes to %s @ 0x%" PRIx32,
             req->content_len, target->label, target->address);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) return sendJsonError(req, 500, esp_err_to_name(err));

    char buf[1024];
    int remaining = req->content_len;
    int written = 0;
    while (remaining > 0) {
        int got = httpd_req_recv(req, buf, std::min<int>(remaining, (int)sizeof(buf)));
        if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (got <= 0) {
            esp_ota_abort(handle);
            return sendJsonError(req, 400, "request body truncated");
        }
        err = esp_ota_write(handle, buf, got);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            return sendJsonError(req, 500, esp_err_to_name(err));
        }
        written   += got;
        remaining -= got;
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) return sendJsonError(req, 400, esp_err_to_name(err));
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) return sendJsonError(req, 500, esp_err_to_name(err));

    ESP_LOGW(TAG, "OTA: %d bytes written to %s; rebooting", written, target->label);
    JsonWrapper resp;
    resp.AddItem("status",    std::string("ok"));
    resp.AddItem("written",   written);
    resp.AddItem("partition", std::string(target->label));
    send_json(req, resp);

    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

// ota_state is the field to check after an OTA. The image confirms itself only
// once it has an IP and there is no deadline on that, so a node powered off
// while still "pending_verify" boots the *previous* image next time, silently.
// Wait for "valid" before pulling the plug.
static const char* otaStateName(const esp_partition_t* running) {
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(running, &st) != ESP_OK) return "unknown";
    switch (st) {
        case ESP_OTA_IMG_NEW:            return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
        case ESP_OTA_IMG_VALID:          return "valid";
        case ESP_OTA_IMG_INVALID:        return "invalid";
        case ESP_OTA_IMG_ABORTED:        return "aborted";
        case ESP_OTA_IMG_UNDEFINED:      return "undefined";
    }
    return "unknown";
}

esp_err_t SwitchWebServer::firmware_get_handler(httpd_req_t* req) {
    const esp_app_desc_t*  desc    = esp_app_get_description();
    const esp_partition_t* running = esp_ota_get_running_partition();
    JsonWrapper resp;
    resp.AddItem("version",   std::string(desc->version));
    resp.AddItem("idf_ver",   std::string(desc->idf_ver));
    resp.AddItem("date",      std::string(desc->date));
    resp.AddItem("time",      std::string(desc->time));
    resp.AddItem("partition", std::string(running->label));
    resp.AddItem("ota_state", std::string(otaStateName(running)));
    return send_json(req, resp);
}

esp_err_t SwitchWebServer::config_get_handler(httpd_req_t* req) {
    auto* self = static_cast<SwitchWebServer*>(req->user_ctx);
    JsonWrapper resp = self->settings_.toJson();
    return send_json(req, resp);
}

esp_err_t SwitchWebServer::config_post_handler(httpd_req_t* req) {
    auto* self = static_cast<SwitchWebServer*>(req->user_ctx);
    if (req->content_len > (int)kMaxJsonBodyBytes) {
        return sendJsonError(req, 413, "request body too large");
    }
    std::string body = read_request_body(req);
    if (body.empty()) return sendJsonError(req, 400, "empty body");
    JsonWrapper json = JsonWrapper::Parse(body);
    if (json.Empty()) return sendJsonError(req, 400, "invalid JSON");

    self->settings_.loadFromJson(json);
    self->settings_.save();
    self->settings_.log();

    JsonWrapper resp = self->settings_.toJson();
    return send_json(req, resp);
}

// GET /status — what this node is doing and whether the bus is healthy.
//
// ch<N> is flattened one key per channel rather than an array because
// JsonWrapper has no nested containers.
esp_err_t SwitchWebServer::status_get_handler(httpd_req_t* req) {
    auto* self = static_cast<SwitchWebServer*>(req->user_ctx);
    JsonWrapper resp;
    resp.AddItem("uptime",     uptimeString());
    resp.AddItem("heap_free",  (int)esp_get_free_heap_size());
    resp.AddItem("slave_addr", cfg::kSlaveAddr);
    resp.AddItem("baud",       cfg::kBaud);
    resp.AddItem("channels",   node::channelCount());
    resp.AddItem("coils",      (int)node::coils());
    for (int i = 0; i < node::channelCount(); ++i) {
        resp.AddItem("ch" + std::to_string(i),
                     std::string(node::channelState(i) ? "on" : "off"));
    }
    resp.AddItem("writes",          (int)node::writeCount());
    resp.AddItem("ms_since_write",  (int)node::msSinceLastWrite());
    resp.AddItem("failsafe_ms",     self->settings_.failsafeMs);
    resp.AddItem("failsafe_trips",  (int)node::tripCount());
    resp.AddItem("tripped",         node::tripped());

    // The clock the master pushes over RS485, and the reason it is worth
    // having: a trip count with an hour attached to it.
    resp.AddItem("time",            wallTimeString(node::timeSet()
                                                   ? (uint32_t)time(nullptr) : 0));
    resp.AddItem("time_set",        node::timeSet());
    resp.AddItem("time_syncs",      (int)node::timeSyncs());
    resp.AddItem("time_source",     std::string(node::timeSource()));
    resp.AddItem("last_trip_at",    wallTimeString(node::lastTripAt()));

    // Power-related, so a current measurement can be matched to what the board
    // was actually running at rather than to what the source says today.
    resp.AddItem("cpu_mhz",         CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    resp.AddItem("wifi_ps",         self->settings_.wifiPs);
    resp.AddItem("ble",             std::string(blestatus::stateText()));
    resp.AddItem("version",         std::string(esp_app_get_description()->version));

    // The node lives in a sealed enclosure under the fairing, so signal margin
    // is worth seeing directly rather than inferring it from ping times, which
    // wifi_ps inflates on its own.
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        resp.AddItem("rssi",         (int)ap.rssi);
        resp.AddItem("wifi_channel", (int)ap.primary);
    }
    return send_json(req, resp);
}

// POST /output — {"channel":0,"set":"on"|"off"|"toggle"}
//
// For bench work and for identifying which physical output is which. Note this
// feeds the comms watchdog (see NodeState.h), so a channel set here stays set;
// it is not quietly undone five seconds later.
esp_err_t SwitchWebServer::output_post_handler(httpd_req_t* req) {
    if (req->content_len > (int)kMaxJsonBodyBytes) {
        return sendJsonError(req, 413, "request body too large");
    }
    std::string body = read_request_body(req);
    if (body.empty()) return sendJsonError(req, 400, "empty body");
    JsonWrapper json = JsonWrapper::Parse(body);
    if (json.Empty()) return sendJsonError(req, 400, "invalid JSON");

    int ch = -1;
    if (!json.GetField("channel", ch)) {
        return sendJsonError(req, 400, "need an integer 'channel'");
    }
    std::string set;
    if (!json.GetField("set", set)) {
        return sendJsonError(req, 400, "need 'set' of on, off or toggle");
    }

    bool want;
    if (set == "on")          want = true;
    else if (set == "off")    want = false;
    else if (set == "toggle") want = !node::channelState(ch);
    else return sendJsonError(req, 400, "'set' must be on, off or toggle");

    if (!node::setChannel(ch, want)) {
        return sendJsonError(req, 400, "channel out of range");
    }

    JsonWrapper resp;
    resp.AddItem("channel", ch);
    resp.AddItem("state",   std::string(want ? "on" : "off"));
    resp.AddItem("coils",   (int)node::coils());
    return send_json(req, resp);
}

// POST /uart_test — {"ms": 3000}, transmit for that long so the RS485 module's
// TX LED lights and the transmit half of the wiring can be proved before a
// master exists. Blocks for the duration; the response comes afterwards.
//
// Refused while a master is actually driving the bus. This puts raw bytes on the
// shared RS485 pair for seconds at a time, which collides with every Modbus
// transaction for the duration and trips the node's failsafe — on a moving
// vehicle, that is the driving lights going out. It was written as a bench tool
// back when reaching it meant a serial cable; it is now one curl away over
// Wi-Fi, so it needs to say no by itself.
esp_err_t SwitchWebServer::uart_test_post_handler(httpd_req_t* req) {
    auto* self = static_cast<SwitchWebServer*>(req->user_ctx);

    int  ms    = 3000;
    bool force = false;
    if (req->content_len > 0 && req->content_len <= (int)kMaxJsonBodyBytes) {
        JsonWrapper json = JsonWrapper::Parse(read_request_body(req));
        if (!json.Empty()) {
            json.GetField("ms", ms);
            json.GetField("force", force);
        }
    }

    // Silence for longer than the failsafe window means nothing is controlling
    // this node, so there is nothing to jam.
    if (!force && node::msSinceLastWrite() < (uint32_t)self->settings_.failsafeMs) {
        return sendJsonError(req, 409,
                             "a master is driving the bus; transmitting would jam it "
                             "(resend with \"force\":true if that is intended)");
    }

    const int sent = node::uartTest(ms);

    JsonWrapper resp;
    resp.AddItem("sent_bytes", sent);
    resp.AddItem("tx_gpio",    cfg::kPinTxd);
    resp.AddItem("baud",       cfg::kBaud);
    return send_json(req, resp);
}
