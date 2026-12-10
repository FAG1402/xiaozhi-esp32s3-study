#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "board.h"
#include "display.h"

namespace WebBridge {

// URL Backend Vercel (sudah termasuk /api, tanpa garis miring di akhir)
static const char* API_BASE = "https://studywithxiaozhi.vercel.app/api";
static const char* DEVICE_ID = "esp32-s3-01";
static const char* WB_TAG = "WebBridge";

enum class JobType {
    kHeartbeat,
    kLogTurn
};

struct WorkItem {
    JobType type;
    std::string req_id;
    std::string user_text;
    std::string ai_text;
};

inline std::mutex& GetTurnMutex() {
    static std::mutex mtx;
    return mtx;
}

inline std::atomic<bool>& HeartbeatInFlight() {
    static std::atomic<bool> busy{false};
    return busy;
}

inline std::string& ActiveReqId() {
    static std::string s;
    return s;
}

inline std::string& LastHandledReqId() {
    static std::string s;
    return s;
}

inline std::string& PendingUserText() {
    static std::string s;
    return s;
}

inline std::string& PendingAiText() {
    static std::string s;
    return s;
}

inline std::string& CachedOtpCode() {
    static std::string s;
    return s;
}

inline std::string& CachedOtpMessage() {
    static std::string s;
    return s;
}

inline std::string& LastReportedOtp() {
    static std::string s;
    return s;
}

inline std::string& ActivePrompt() {
    static std::string s =
        "Kamu adalah Xiaozhi, asisten belajar interaktif untuk siswa SMK Teknik Elektronika "
        "Industri pada materi Operational Amplifier (Op-Amp) dengan metode Socratic.";
    return s;
}

inline const std::string& GetSystemPrompt() {
    return ActivePrompt();
}

inline std::string& ShortCode() {
    static std::string s = "K1";
    return s;
}

inline std::string& StudyMode() {
    static std::string s = "STUDY";
    return s;
}

inline std::function<void(const std::string&)>& WebPromptHandler() {
    static std::function<void(const std::string&)> cb;
    return cb;
}

inline void SetWebPromptHandler(std::function<void(const std::string&)> cb) {
    WebPromptHandler() = std::move(cb);
}

inline QueueHandle_t& GetQueue() {
    static QueueHandle_t q = nullptr;
    return q;
}

inline void SaveConfigNVS(const std::string& ssid, const std::string& pass,
                          const std::string& prompt, const std::string& code,
                          const std::string& mode) {
    nvs_handle_t h;
    if (nvs_open("web_cfg", NVS_READWRITE, &h) == ESP_OK) {
        if (!ssid.empty()) nvs_set_str(h, "ssid", ssid.c_str());
        if (!pass.empty()) nvs_set_str(h, "pass", pass.c_str());
        if (!prompt.empty()) nvs_set_str(h, "prompt", prompt.c_str());
        if (!code.empty()) nvs_set_str(h, "short_code", code.c_str());
        if (!mode.empty()) nvs_set_str(h, "mode", mode.c_str());
        nvs_commit(h);
        nvs_close(h);
    }
}

inline void ApplySessionFromJson(cJSON* root) {
    if (!root) return;
    cJSON* sc = cJSON_GetObjectItem(root, "short_code");
    cJSON* md = cJSON_GetObjectItem(root, "mode");
    if (cJSON_IsString(sc) && cJSON_IsString(md)) {
        std::string new_code = sc->valuestring;
        std::string new_mode = md->valuestring;
        if (!new_code.empty() && !new_mode.empty() &&
            (new_code != ShortCode() || new_mode != StudyMode())) {
            ShortCode() = new_code;
            StudyMode() = new_mode;
            std::string info = ShortCode() + "|" + StudyMode();
            auto display = Board::GetInstance().GetDisplay();
            if (display != nullptr) {
                display->SetSessionInfo(info);
            }
        }
    }
}

inline std::string HttpPostJson(const char* endpoint, cJSON* root) {
    std::string url = std::string(API_BASE) + endpoint;
    std::string resp;
    char* body = cJSON_PrintUnformatted(root);
    if (!body) {
        cJSON_Delete(root);
        return resp;
    }

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 8000;
    cfg.keep_alive_enable = true;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = [](esp_http_client_event_t* e) -> esp_err_t {
        if (e->event_id == HTTP_EVENT_ON_DATA && e->user_data) {
            static_cast<std::string*>(e->user_data)->append((char*)e->data, e->data_len);
        }
        return ESP_OK;
    };
    cfg.user_data = &resp;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, body, strlen(body));
        esp_err_t err = esp_http_client_perform(client);
        if (err != ESP_OK) {
            ESP_LOGW(WB_TAG, "POST %s gagal: %s", endpoint, esp_err_to_name(err));
        } else {
            int status = esp_http_client_get_status_code(client);
            if (status != 200) {
                ESP_LOGW(WB_TAG, "POST %s HTTP %d: %s", endpoint, status, resp.c_str());
            }
        }
        esp_http_client_cleanup(client);
    }

    cJSON_free(body);
    cJSON_Delete(root);
    return resp;
}

inline void EnsureWorkerStarted();

inline void EnqueueJob(WorkItem* item, bool high_priority = false) {
    EnsureWorkerStarted();
    QueueHandle_t q = GetQueue();
    BaseType_t sent = pdFALSE;
    if (q != nullptr) {
        sent = high_priority ? xQueueSendToFront(q, &item, 0) : xQueueSend(q, &item, 0);
    }
    if (sent != pdTRUE) {
        if (item->type == JobType::kHeartbeat) {
            HeartbeatInFlight().store(false);
        }
        delete item;
    }
}

inline void ReplyDirectToWeb(const std::string& req_id, const std::string& user_text,
                             const std::string& ai_text) {
    auto* item = new WorkItem{JobType::kLogTurn, req_id, user_text, ai_text};
    EnqueueJob(item, !req_id.empty());
}

inline void ProcessPendingPromptFromJson(cJSON* json) {
    if (!json) return;
    cJSON* pending = cJSON_GetObjectItem(json, "pending_prompt");
    if (!cJSON_IsObject(pending)) return;

    cJSON* req_item = cJSON_GetObjectItem(pending, "req_id");
    cJSON* txt_item = cJSON_GetObjectItem(pending, "user_text");
    if (!cJSON_IsString(req_item) || !cJSON_IsString(txt_item)) return;

    std::string req_id = req_item->valuestring;
    std::string user_text = txt_item->valuestring;
    if (req_id.empty() || user_text.empty()) return;

    std::string cached_otp;
    std::string cached_msg;
    bool already_handled = false;

    {
        std::lock_guard<std::mutex> lock(GetTurnMutex());
        if (req_id == LastHandledReqId()) {
            already_handled = true;
        } else {
            LastHandledReqId() = req_id;
            ActiveReqId() = req_id;
            PendingUserText() = user_text;
            PendingAiText().clear();
            cached_otp = CachedOtpCode();
            cached_msg = CachedOtpMessage();
        }
    }

    if (already_handled) return;

    ApplySessionFromJson(pending);
    ESP_LOGI(WB_TAG, "Prompt Web masuk [%s]: %s", req_id.c_str(), user_text.c_str());

    // Jika perangkat masih menunggu aktivasi OTP, langsung kirim kode OTP 6 digit ke web
    if (!cached_otp.empty()) {
        std::string otp_reply = "Kode OTP Aktivasi Xiaozhi: " + cached_otp;
        if (!cached_msg.empty()) {
            otp_reply += " (" + cached_msg + ")";
        }
        {
            std::lock_guard<std::mutex> lock(GetTurnMutex());
            ActiveReqId().clear();
            PendingUserText().clear();
            PendingAiText().clear();
        }
        ReplyDirectToWeb(req_id, user_text, otp_reply);
        return;
    }

    auto handler = WebPromptHandler();
    if (handler) {
        handler(user_text);
    } else {
        {
            std::lock_guard<std::mutex> lock(GetTurnMutex());
            ActiveReqId().clear();
            PendingUserText().clear();
        }
        ReplyDirectToWeb(req_id, user_text, "Handler Xiaozhi di ESP32-S3 belum siap.");
    }
}

inline void WorkerTask(void* arg) {
    QueueHandle_t q = GetQueue();
    WorkItem* item = nullptr;

    while (true) {
        if (xQueueReceive(q, &item, portMAX_DELAY) == pdTRUE && item != nullptr) {
            if (item->type == JobType::kHeartbeat) {
                char ip_str[16] = "";
                esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                if (netif) {
                    esp_netif_ip_info_t ip_info;
                    if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
                        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ip_info.ip));
                    }
                }

                int rssi = 0;
                wifi_ap_record_t ap_info;
                if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                    rssi = ap_info.rssi;
                }

                cJSON* root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "device_id", DEVICE_ID);
                cJSON_AddStringToObject(root, "ip", ip_str);
                cJSON_AddNumberToObject(root, "rssi", rssi);
                cJSON_AddNumberToObject(root, "free_heap", (double)esp_get_free_heap_size());

                std::string resp = HttpPostJson("/heartbeat", root);
                HeartbeatInFlight().store(false);

                if (!resp.empty()) {
                    cJSON* json = cJSON_Parse(resp.c_str());
                    if (json) {
                        ApplySessionFromJson(json);
                        ProcessPendingPromptFromJson(json);
                        cJSON_Delete(json);
                    }
                }
            } else if (item->type == JobType::kLogTurn) {
                cJSON* root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "device_id", DEVICE_ID);
                cJSON_AddStringToObject(root, "short_code", ShortCode().c_str());
                cJSON_AddStringToObject(root, "mode", StudyMode().c_str());
                if (!item->req_id.empty()) {
                    cJSON_AddStringToObject(root, "req_id", item->req_id.c_str());
                }
                cJSON_AddStringToObject(root, "user_text", item->user_text.c_str());
                cJSON_AddStringToObject(root, "ai_text", item->ai_text.c_str());

                ESP_LOGI(WB_TAG, "Mengirim log percakapan ke Web (req_id=%s, len=%u)...",
                         item->req_id.empty() ? "none" : item->req_id.c_str(),
                         (unsigned)item->ai_text.size());
                HttpPostJson("/log", root);
            }
            delete item;
            item = nullptr;
        }
    }
}

inline void EnsureWorkerStarted() {
    if (GetQueue() == nullptr) {
        GetQueue() = xQueueCreate(16, sizeof(WorkItem*));
        if (GetQueue() != nullptr) {
            // Stack 10240 byte agar TLS handshake & payload jawaban panjang ke Vercel stabil
            xTaskCreate(WorkerTask, "web_bridge", 10240, nullptr, 3, nullptr);
        }
    }
}

// 1. Dipanggil di ActivationTask() saat Wi-Fi terhubung
inline void SyncConfig() {
    EnsureWorkerStarted();
    std::string url = std::string(API_BASE) + "/config?device_id=" + DEVICE_ID;
    std::string resp;

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;
    cfg.keep_alive_enable = true;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = [](esp_http_client_event_t* e) -> esp_err_t {
        if (e->event_id == HTTP_EVENT_ON_DATA && e->user_data) {
            static_cast<std::string*>(e->user_data)->append((char*)e->data, e->data_len);
        }
        return ESP_OK;
    };
    cfg.user_data = &resp;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        if (esp_http_client_perform(client) == ESP_OK &&
            esp_http_client_get_status_code(client) == 200) {
            cJSON* root = cJSON_Parse(resp.c_str());
            if (root) {
                std::string ssid, pass;
                cJSON* s = cJSON_GetObjectItem(root, "wifi_ssid");
                cJSON* p = cJSON_GetObjectItem(root, "wifi_pass");
                cJSON* pr = cJSON_GetObjectItem(root, "system_prompt");
                if (cJSON_IsString(s)) ssid = s->valuestring;
                if (cJSON_IsString(p)) pass = p->valuestring;
                if (cJSON_IsString(pr)) ActivePrompt() = pr->valuestring;

                ApplySessionFromJson(root);
                SaveConfigNVS(ssid, pass, ActivePrompt(), ShortCode(), StudyMode());
                cJSON_Delete(root);
                ESP_LOGI(WB_TAG, "SyncConfig sukses: %s|%s", ShortCode().c_str(),
                         StudyMode().c_str());
            }
        } else {
            ESP_LOGW(WB_TAG, "SyncConfig dilewati (offline / server tidak terjangkau)");
        }
        esp_http_client_cleanup(client);
    }
}

// 2. Dipanggil di Application::Run() setiap 2 detik untuk polling prompt web & status
inline void SendHeartbeat() {
    bool expected = false;
    if (!HeartbeatInFlight().compare_exchange_strong(expected, true)) {
        return;  // Skip jika request heartbeat sebelumnya masih berjalan
    }
    auto* item = new WorkItem{JobType::kHeartbeat, "", "", ""};
    EnqueueJob(item, false);
}

// 3. Dipanggil saat kode OTP 6 digit muncul di ShowActivationCode()
inline void OnActivationCode(const std::string& code, const std::string& message) {
    if (code.empty()) return;
    std::string req_id;
    bool should_send = false;
    {
        std::lock_guard<std::mutex> lock(GetTurnMutex());
        CachedOtpCode() = code;
        CachedOtpMessage() = message;
        if (LastReportedOtp() != code || !ActiveReqId().empty()) {
            LastReportedOtp() = code;
            req_id = std::move(ActiveReqId());
            ActiveReqId().clear();
            should_send = true;
        }
    }
    if (!should_send) return;

    std::string otp_text = "Kode OTP Aktivasi Xiaozhi: " + code;
    if (!message.empty()) {
        otp_text += " (" + message + ")";
    }
    ESP_LOGI(WB_TAG, "Meneruskan OTP ke Web: %s", otp_text.c_str());
    ReplyDirectToWeb(req_id, "[AKTIVASI PERANGKAT] Kode OTP 6 Digit", otp_text);
}

// 4. Dipanggil saat aktivasi selesai agar cache OTP dibersihkan
inline void ClearActivationCode() {
    std::lock_guard<std::mutex> lock(GetTurnMutex());
    CachedOtpCode().clear();
    CachedOtpMessage().clear();
    LastReportedOtp().clear();
}

// 5. Dipanggil saat STT mendeteksi ucapan siswa
inline void OnUserSpeech(const char* text) {
    if (!text || text[0] == '\0') return;
    std::lock_guard<std::mutex> lock(GetTurnMutex());
    PendingUserText() = text;
    PendingAiText().clear();
}

// 6. Dipanggil saat TTS memulai setiap kalimat jawaban AI
inline void OnAiResponse(const char* text) {
    if (!text || text[0] == '\0') return;
    std::lock_guard<std::mutex> lock(GetTurnMutex());
    if (!PendingAiText().empty()) {
        PendingAiText() += " ";
    }
    PendingAiText() += text;
}

// 7. Dipanggil saat TTS selesai berbicara untuk mengirim satu paket diskusi ke Logbook & Web
inline void FlushConversationTurn() {
    std::string req_id, u, a;
    {
        std::lock_guard<std::mutex> lock(GetTurnMutex());
        req_id = std::move(ActiveReqId());
        u = std::move(PendingUserText());
        a = std::move(PendingAiText());
        ActiveReqId().clear();
        PendingUserText().clear();
        PendingAiText().clear();
    }
    if (u.empty() && a.empty()) return;

    auto* item = new WorkItem{JobType::kLogTurn, std::move(req_id), std::move(u), std::move(a)};
    EnqueueJob(item, !item->req_id.empty());
}

// 8. Jika permintaan dari web gagal dikirim karena protokol belum tersambung
inline void FailActiveWebRequest(const std::string& reason) {
    std::string req_id, u;
    {
        std::lock_guard<std::mutex> lock(GetTurnMutex());
        req_id = std::move(ActiveReqId());
        u = std::move(PendingUserText());
        ActiveReqId().clear();
        PendingUserText().clear();
        PendingAiText().clear();
    }
    if (!req_id.empty()) {
        ReplyDirectToWeb(req_id, u, reason);
    }
}

}  // namespace WebBridge