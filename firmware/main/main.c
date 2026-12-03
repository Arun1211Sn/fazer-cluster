/*
 * Fazer cluster telemetry: read the bike's analogue/pulse signals and broadcast
 * them to the head unit over its own Wi-Fi AP.
 *
 * The ESP32 is the access point and the phone joins it. A bike carries no
 * infrastructure - no router, no DHCP, no internet - so anything that assumes a
 * network already exists is wrong on the move.
 */
#include <errno.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "fzc_protocol.h"
#include "odo_policy.h"
#include "signals.h"

static const char *TAG = "fzc";

#define AP_SSID      "FazerCluster"
#define AP_PASS      "fazer12345"      /* WPA2 needs >= 8 chars */
#define AP_CHANNEL   6
#define PUBLISH_HZ   20

static fzc_cal_t s_cal;
static int s_data_sock = -1;

/* Telemetry destination. Android's wifi stack filters broadcast and multicast
 * frames for power saving unless the app holds a WifiManager.MulticastLock, so
 * a broadcast cluster feed simply never arrives - proven on the bench, where
 * unicast replies on the config port worked while not one broadcast frame did.
 * Rather than depend on the receiver taking that lock, the client announces
 * itself on the config port and we unicast to it. Broadcast stays as the
 * fallback so a listener that has not announced itself still sees something. */
static volatile uint32_t s_client_ip;      /* network order, 0 = none */
static volatile int64_t  s_client_seen_us;
#define CLIENT_TIMEOUT_US  10000000        /* forget a silent client after 10 s */

/* ---------- calibration persistence ---------------------------------- */

static void cal_defaults(fzc_cal_t *c)
{
    memset(c, 0, sizeof(*c));
    /* Placeholders, not measurements. The FZ16 manual publishes none of these,
     * and the sibling Fazer manuals disagree with each other, so they must be
     * measured on the bike. calibrated stays false until they are. */
    c->spd_ppr = 1;
    c->wheel_mm = 1890;      /* 100/80-17 rear, rough rolling circumference */
    c->tach_ppr = 1;
    c->fuel_r_e = 100;
    c->fuel_r_f = 7;
    c->fuel_cap_ml = 12000;  /* Fazer v1 tank is 12 L */
    c->calibrated = false;
    c->sim = false;
}

static void cal_load(fzc_cal_t *c)
{
    cal_defaults(c);
    nvs_handle_t h;
    if (nvs_open("fzc", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no stored calibration; using defaults");
        return;
    }
    size_t len = sizeof(*c);
    if (nvs_get_blob(h, "cal", c, &len) != ESP_OK || len != sizeof(*c)) {
        ESP_LOGW(TAG, "stored calibration unreadable; using defaults");
        cal_defaults(c);
    }
    /* Kept apart from the calibration blob, so adding it did not invalidate stored ones. */
    uint16_t div = 0;
    if (nvs_get_u16(h, "batt_div", &div) == ESP_OK) signals_set_battery_divider(div);
    nvs_close(h);
}

static void cal_save(const fzc_cal_t *c)
{
    nvs_handle_t h;
    if (nvs_open("fzc", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "cannot open NVS to save");
        return;
    }
    nvs_set_blob(h, "cal", c, sizeof(*c));
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "calibration saved");
}

/* ---------- odometer --------------------------------------------------- */

/* The board's distance count survives power loss in NVS; the head unit adds the bike's offset. */
#define ODO_STOP_US 5000000   /* at a standstill this long after moving: save */
static uint32_t s_odo_saved;

static void odo_load(void)
{
    nvs_handle_t h;
    uint32_t m = 0;
    if (nvs_open("fzc", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "odo_m", &m);
        nvs_close(h);
    }
    s_odo_saved = m;
    signals_set_odo(m);
    ESP_LOGI(TAG, "odometer count from flash: %lu m", (unsigned long)m);
}

static void odo_save(uint32_t m)
{
    nvs_handle_t h;
    if (nvs_open("fzc", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "cannot open NVS to save the odometer");
        return;
    }
    if (nvs_set_u32(h, "odo_m", m) == ESP_OK && nvs_commit(h) == ESP_OK) s_odo_saved = m;
    nvs_close(h);
}

/* Called at the publish rate with the latest sample. */
static void odo_track(const fzc_state_t *st)
{
    static int64_t still_since_us;
    int64_t now = esp_timer_get_time();
    if (st->speed_mps > 0.1f) {
        still_since_us = 0;
    } else if (still_since_us == 0) {
        still_since_us = now;
    }
    bool stopped = still_since_us != 0 && now - still_since_us >= ODO_STOP_US;
    /* A simulated ride's distance is not the bike's. */
    if (!s_cal.sim && odo_should_save(st->odo_m, s_odo_saved, stopped)) odo_save(st->odo_m);
}

/* ---------- wifi ------------------------------------------------------ */

static void wifi_start_ap(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t ap = {0};
    strncpy((char *)ap.ap.ssid, AP_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(AP_SSID);
    strncpy((char *)ap.ap.password, AP_PASS, sizeof(ap.ap.password));
    ap.ap.channel = AP_CHANNEL;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* The cluster is the only thing this radio does; no power saving, because
     * the latency it introduces shows up directly as a stuttering needle. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "AP up: ssid=%s ch=%d ip=192.168.4.1", AP_SSID, AP_CHANNEL);
}

/* ---------- telemetry ------------------------------------------------- */

static void publish_task(void *arg)
{
    struct sockaddr_in dst = {
        .sin_family = AF_INET,
        .sin_port = htons(FZC_PORT_DATA),
    };

    s_data_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int yes = 1;
    setsockopt(s_data_sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

    uint32_t seq = 0;
    const TickType_t period = pdMS_TO_TICKS(1000 / PUBLISH_HZ);
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        fzc_state_t st;
        signals_sample(&st);
        odo_track(&st);

        fzc_frame_ext_t x = {0};
        fzc_frame_t *fp = &x.frame;
        fp->magic = FZC_MAGIC;
        fp->version = FZC_VERSION;
        fp->flags = st.flags;
        fp->seq = seq++;
        fp->uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
        fp->speed_cms = (uint16_t)(st.speed_mps * 100.0f);
        fp->rpm = st.rpm;
        fp->fuel_ml_div10 = (uint16_t)(st.fuel_ml / 10);
        fp->gear = st.gear;
        fp->odo_m = st.odo_m;
        fp->crc32 = fzc_crc32(fp, sizeof(*fp) - sizeof(fp->crc32));
        x.trailer.battery_mv = st.battery_mv;
        x.trailer.flags = st.battery_valid ? FZC_T_BATTERY_VALID : 0;
        fzc_frame_t f = *fp;   /* the console line below reads the base frame */

        /* Unicast to whoever announced itself most recently; fall back to
         * broadcast when nobody has, so a plain listener still sees traffic. */
        uint32_t ip = s_client_ip;
        if (ip != 0 && (esp_timer_get_time() - s_client_seen_us) > CLIENT_TIMEOUT_US) {
            ip = 0;
            s_client_ip = 0;
            ESP_LOGW(TAG, "client went quiet; back to broadcast");
        }
        dst.sin_addr.s_addr = ip ? ip : inet_addr(FZC_BROADCAST);

        int sent = sendto(s_data_sock, &x, sizeof(x), 0,
                          (struct sockaddr *)&dst, sizeof(dst));
        /* A failing socket was invisible before: sendto's result was discarded,
         * so "publishing" and "shouting into a closed fd" looked identical in
         * the log. Report the first failure and then every 100th. */
        if (sent < 0) {
            static uint32_t fails;
            if (fails == 0 || (fails % 100) == 0) {
                ESP_LOGE(TAG, "sendto failed: errno=%d (fail #%lu)",
                         errno, (unsigned long)fails + 1);
            }
            fails++;
        }

        /* One decoded line a second on the console. The UDP side cannot be
         * observed without joining the AP, so this is what makes a bench test
         * possible with only a serial cable attached. */
        if ((f.seq % PUBLISH_HZ) == 0) {
            ESP_LOGI(TAG,
                "seq=%lu %5.1f km/h %5u rpm gear=%s fuel=%lu ml odo=%lu m flags=0x%04x%s",
                (unsigned long)f.seq, st.speed_mps * 3.6f, f.rpm,
                f.gear == FZC_GEAR_UNKNOWN ? "?" :
                    (f.gear == FZC_GEAR_NEUTRAL ? "N" :
                     (const char[]){'0' + f.gear, 0}),
                (unsigned long)st.fuel_ml, (unsigned long)f.odo_m, f.flags,
                (f.flags & FZC_F_UNCALIBRATED) ? "  [UNCALIBRATED]" : "");
        }

        /* Absolute delay, so a slow tick does not make the publish rate drift. */
        vTaskDelayUntil(&last, period);
    }
}

/* ---------- calibration channel --------------------------------------- */

static bool cal_set(fzc_cal_t *c, const char *key, long v)
{
    if      (!strcmp(key, "spd_ppr"))  c->spd_ppr = (uint16_t)v;
    else if (!strcmp(key, "wheel_mm")) c->wheel_mm = (uint16_t)v;
    else if (!strcmp(key, "tach_ppr")) c->tach_ppr = (uint16_t)v;
    else if (!strcmp(key, "fuel_r_e")) c->fuel_r_e = (uint16_t)v;
    else if (!strcmp(key, "fuel_r_f")) c->fuel_r_f = (uint16_t)v;
    else if (!strcmp(key, "fuel_cap")) c->fuel_cap_ml = (uint32_t)v;
    else if (!strcmp(key, "sim"))      c->sim = (v != 0);
    else if (!strcmp(key, "calibrated")) c->calibrated = (v != 0);
    else if (!strncmp(key, "gear_r", 6) && key[6] >= '1' && key[6] <= '5')
        c->gear_ratio[key[6] - '0'] = (uint16_t)v;
    else return false;
    return true;
}

static void config_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in me = {
        .sin_family = AF_INET,
        .sin_port = htons(FZC_PORT_CONFIG),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    bind(s, (struct sockaddr *)&me, sizeof(me));

    char buf[128], reply[160];
    for (;;) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr *)&from, &flen);
        if (n <= 0) continue;
        buf[n] = '\0';

        /* Any config message doubles as "I am here, send telemetry to me". */
        if (from.sin_addr.s_addr != s_client_ip) {
            ESP_LOGI(TAG, "telemetry client is now %s",
                     inet_ntoa(from.sin_addr));
        }
        s_client_ip = from.sin_addr.s_addr;
        s_client_seen_us = esp_timer_get_time();

        char key[32];
        long val;
        int rlen;
        if (sscanf(buf, "SET %31s %ld", key, &val) == 2) {
            if (cal_set(&s_cal, key, val)) {
                signals_set_cal(&s_cal);
                rlen = snprintf(reply, sizeof(reply), "OK %s %ld\n", key, val);
            } else {
                rlen = snprintf(reply, sizeof(reply), "ERR unknown key %s\n", key);
            }
        } else if (!strncmp(buf, "HELLO", 5)) {
            rlen = snprintf(reply, sizeof(reply), "OK hello %s\n",
                            inet_ntoa(from.sin_addr));
        } else if (!strncmp(buf, "SAVE", 4)) {
            cal_save(&s_cal);
            rlen = snprintf(reply, sizeof(reply), "OK saved\n");
        } else if (!strncmp(buf, "DUMP", 4)) {
            rlen = snprintf(reply, sizeof(reply),
                "spd_ppr=%u wheel_mm=%u tach_ppr=%u fuel_r_e=%u fuel_r_f=%u "
                "fuel_cap=%lu sim=%d calibrated=%d\n",
                s_cal.spd_ppr, s_cal.wheel_mm, s_cal.tach_ppr,
                s_cal.fuel_r_e, s_cal.fuel_r_f,
                (unsigned long)s_cal.fuel_cap_ml, s_cal.sim, s_cal.calibrated);
        } else {
            rlen = snprintf(reply, sizeof(reply), "ERR bad command\n");
        }
        sendto(s, reply, rlen, 0, (struct sockaddr *)&from, flen);
    }
}

/* ---------- entry ----------------------------------------------------- */

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    cal_load(&s_cal);
    signals_init(&s_cal);
    odo_load();
    wifi_start_ap();

    xTaskCreate(publish_task, "publish", 4096, NULL, 6, NULL);
    xTaskCreate(config_task,  "config",  4096, NULL, 4, NULL);

    ESP_LOGI(TAG, "running; %s",
             s_cal.calibrated ? "calibrated" : "UNCALIBRATED - values are guesses");
}
