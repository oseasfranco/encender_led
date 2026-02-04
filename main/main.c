
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_netif.h"
#include "esp_task_wdt.h"
#include "mqtt_client.h"
#include "driver/gpio.h"
#include "cJSON.h"
#include <string.h>
#include <stdlib.h>
#include "esp_wifi.h"

// Nivel de log: menuconfig → Component config → Log output → Default log verbosity (Warn en producción).
#ifdef CONFIG_APP_OTA_ENABLE
#include "esp_https_ota.h"
#endif

// =====================
// Configuración centralizada (defaults; se sobreescriben desde NVS si existen)
// =====================
#define WIFI_CONNECTED_BIT    BIT0
#define LED_GPIO              2
#define WIFI_TIMEOUT_MS       20000
#define TELEMETRY_INTERVAL_MS 20000
#define MQTT_TOPIC_MAX        128
#define MQTT_DATA_MAX         512
#define WDT_TIMEOUT_S         60
#define MQTT_RECONNECT_BASE_S 5
#define MQTT_RECONNECT_MAX_S  120

#define NVS_NAMESPACE          "prod_cfg"
#define NVS_KEY_WIFI_SSID      "wifi_ssid"
#define NVS_KEY_WIFI_PASS      "wifi_pass"
#define NVS_KEY_MQTT_URI       "mqtt_uri"
#define NVS_KEY_MQTT_TOKEN     "mqtt_token"

#define WIFI_SSID_DEFAULT      "Galaxy A10sdc46"
#define WIFI_PASS_DEFAULT      "fvtx9351"
#define MQTT_URI_DEFAULT       "mqtt://thinkboard.spk.com.pe:1883"
#define MQTT_TOKEN_DEFAULT     "dsxeosQOjgpVr326AhLm"

#define WIFI_SSID_MAX          32
#define WIFI_PASS_MAX          64
#define MQTT_URI_MAX           128
#define MQTT_TOKEN_MAX         64

static const char *TAG = "PROD_APP";

// Variables Globales para la seguridad de reconexión
int retry_delay_ms = 2000;           // Tiempo inicial de 2 segundos
const int max_retry_delay_ms = 60000; // Tiempo máximo de 60 segundos

static EventGroupHandle_t s_wifi_event_group;
static esp_mqtt_client_handle_t mqtt_client = NULL;
static volatile bool mqtt_connected = false;

static char s_wifi_ssid[WIFI_SSID_MAX + 1];
static char s_wifi_pass[WIFI_PASS_MAX + 1];
static char s_mqtt_uri[MQTT_URI_MAX + 1];
static char s_mqtt_token[MQTT_TOKEN_MAX + 1];

// =====================
// NVS: cargar/guardar credenciales (WiFi y MQTT)
// =====================
static void load_credentials_from_nvs(void) {
    nvs_handle_t h;
    size_t len;

    strncpy(s_wifi_ssid, WIFI_SSID_DEFAULT, WIFI_SSID_MAX);
    s_wifi_ssid[WIFI_SSID_MAX] = '\0';
    strncpy(s_wifi_pass, WIFI_PASS_DEFAULT, WIFI_PASS_MAX);
    s_wifi_pass[WIFI_PASS_MAX] = '\0';
    strncpy(s_mqtt_uri, MQTT_URI_DEFAULT, MQTT_URI_MAX);
    s_mqtt_uri[MQTT_URI_MAX] = '\0';
    strncpy(s_mqtt_token, MQTT_TOKEN_DEFAULT, MQTT_TOKEN_MAX);
    s_mqtt_token[MQTT_TOKEN_MAX] = '\0';

    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGI(TAG, "NVS: namespace no existe, usando defaults (llame save_credentials_to_nvs para persistir)");
        return;
    }
    len = WIFI_SSID_MAX + 1;
    if (nvs_get_str(h, NVS_KEY_WIFI_SSID, s_wifi_ssid, &len) == ESP_ERR_NVS_NOT_FOUND) {
        nvs_set_str(h, NVS_KEY_WIFI_SSID, s_wifi_ssid);
        nvs_set_str(h, NVS_KEY_WIFI_PASS, s_wifi_pass);
        nvs_set_str(h, NVS_KEY_MQTT_URI, s_mqtt_uri);
        nvs_set_str(h, NVS_KEY_MQTT_TOKEN, s_mqtt_token);
        nvs_commit(h);
        ESP_LOGI(TAG, "NVS: credenciales por defecto guardadas");
    } else {
        len = WIFI_PASS_MAX + 1;
        nvs_get_str(h, NVS_KEY_WIFI_PASS, s_wifi_pass, &len);
        len = MQTT_URI_MAX + 1;
        nvs_get_str(h, NVS_KEY_MQTT_URI, s_mqtt_uri, &len);
        len = MQTT_TOKEN_MAX + 1;
        nvs_get_str(h, NVS_KEY_MQTT_TOKEN, s_mqtt_token, &len);
        ESP_LOGI(TAG, "NVS: credenciales cargadas");
    }
    nvs_close(h);
}

__attribute__((unused))
static void save_credentials_to_nvs(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, NVS_KEY_WIFI_SSID, s_wifi_ssid);
    nvs_set_str(h, NVS_KEY_WIFI_PASS, s_wifi_pass);
    nvs_set_str(h, NVS_KEY_MQTT_URI, s_mqtt_uri);
    nvs_set_str(h, NVS_KEY_MQTT_TOKEN, s_mqtt_token);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "NVS: credenciales guardadas");
}

// =====================
// GPIO
// =====================
static void init_gpio() {
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_GPIO, 0);
}

// =====================
// MQTT callback
// =====================
static void mqtt_event_handler_cb(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t) event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG,"MQTT conectado");
            mqtt_connected = true;
            retry_delay_ms = 2000;

            // Suscribirse a atributos
            esp_mqtt_client_subscribe(mqtt_client, "v1/devices/me/attributes/response/+", 1);
            esp_mqtt_client_subscribe(mqtt_client, "v1/devices/me/attributes", 1);

            // Solicitar atributos actuales
            esp_mqtt_client_publish(mqtt_client, "v1/devices/me/attributes/request/1", "{}", 0, 1, 0);
            break;

            case MQTT_EVENT_DISCONNECTED:
                    mqtt_connected = false; 
                        ESP_LOGW(TAG, "MQTT desconectado. La tarea de reconexión tomará el mando.");
    // NO poner vTaskDelay aquí
                break;

        case MQTT_EVENT_DATA: {
            size_t topic_len = (event->topic_len < MQTT_TOPIC_MAX - 1) ? (size_t)event->topic_len : MQTT_TOPIC_MAX - 1;
            size_t data_len  = (event->data_len  < MQTT_DATA_MAX  - 1) ? (size_t)event->data_len  : MQTT_DATA_MAX  - 1;
            char topic[MQTT_TOPIC_MAX];
            char data[MQTT_DATA_MAX];
            memcpy(topic, event->topic, topic_len);
            topic[topic_len] = '\0';
            memcpy(data, event->data, data_len);
            data[data_len] = '\0';

            ESP_LOGI(TAG, "TOPIC RECIBIDO: %s", topic);
            ESP_LOGI(TAG, "DATA RECIBIDA: %s", data);

            if (strstr(topic, "v1/devices/me/attributes")) {
                cJSON *json = cJSON_Parse(data);
                if (!json) {
                    ESP_LOGW(TAG, "Error parseando JSON");
                    break;
                }

                cJSON *comando_item = cJSON_GetObjectItem(json, "comando");
                if (!comando_item) {
                    cJSON *shared_obj = cJSON_GetObjectItem(json, "shared");
                    if (shared_obj) {
                        comando_item = cJSON_GetObjectItem(shared_obj, "comando");
                    }
                }

                if (comando_item && (cJSON_IsBool(comando_item) || cJSON_IsNumber(comando_item))) {
                    bool led_on = cJSON_IsBool(comando_item) ? cJSON_IsTrue(comando_item) : (cJSON_GetNumberValue(comando_item) != 0);
                    gpio_set_level(LED_GPIO, led_on ? 1 : 0);
                    ESP_LOGI(TAG,"LED cambiado a: %d", led_on ? 1 : 0);

                    char payload[64];
                    snprintf(payload, sizeof(payload), "{\"estado\":%d}", gpio_get_level(LED_GPIO));
                    esp_mqtt_client_publish(mqtt_client, "v1/devices/me/attributes", payload, 0, 1, 0);
                    ESP_LOGI(TAG,"Estado reportado: %s", payload);
                } else {
                    ESP_LOGW(TAG,"Atributo 'comando' no encontrado o inválido");
                }

                cJSON_Delete(json);
            }
            break;
        }

        default:
            break;
    }
}

// =====================
// Tarea: reintento MQTT con backoff exponencial
// =====================
static void mqtt_reconnect_task(void *pvParameters) {
    while (1) {
        if (!mqtt_connected && mqtt_client != NULL) {
            // Aquí es donde realmente esperamos
            ESP_LOGW(TAG, "Reintentando conexión en %d segundos...", retry_delay_ms / 1000);
            vTaskDelay(pdMS_TO_TICKS(retry_delay_ms));

            esp_mqtt_client_reconnect(mqtt_client);

            // Backoff exponencial
            if (retry_delay_ms < max_retry_delay_ms) {
                retry_delay_ms *= 2;
            }
        } else {
            // Si ya estamos conectados, solo esperamos un poco para volver a chequear
            vTaskDelay(pdMS_TO_TICKS(5000)); 
            // Importante: al estar conectados, reseteamos el tiempo para la próxima caída
            retry_delay_ms = 2000; 
        }
    }
}
// =====================
// Inicializar MQTT
// =====================
static void init_mqtt(void) {
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_URI_DEFAULT,
        .credentials.username = MQTT_TOKEN_DEFAULT, 
        .credentials.client_id = NULL,
        .session.keepalive = 60,
        .network.timeout_ms = 15000,
        .session.disable_clean_session = false,
        // NO PONGAS NADA MÁS AQUÍ. Borra la línea de 'disable_auto_reconnect'
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler_cb, NULL);
    esp_mqtt_client_start(mqtt_client);
    ESP_LOGI(TAG, "Configuración MQTT enviada al driver...");
}
// =====================
// WiFi evento
// =====================
static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t event_id, void* event_data) {
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi desconectado, reconectando...");
        esp_wifi_connect();
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// =====================
// Telemetría simulada (incluye alimentación del watchdog)
// =====================
void telemetry_task(void *pvParameters) {
    // ESTA LÍNEA ES FUNDAMENTAL: Registra la tarea actual en el Watchdog
    esp_task_wdt_add(NULL); 

    while (1) {
        // ESTA LÍNEA INFORMA QUE LA TAREA SIGUE VIVA:
        esp_task_wdt_reset(); 

        if (mqtt_connected) {
            int temp = 20 + (rand() % 15);
            int hum  = 30 + (rand() % 50);
            char payload[64];
            snprintf(payload, sizeof(payload), "{\"temp\":%d,\"hum\":%d}", temp, hum);
            esp_mqtt_client_publish(mqtt_client, "v1/devices/me/telemetry", payload, 0, 1, 0);
            ESP_LOGI(TAG, "Telemetría publicada: %s", payload);
        }

        vTaskDelay(pdMS_TO_TICKS(TELEMETRY_INTERVAL_MS)); 
    }
}
// OTA (solo si APP_OTA_ENABLE y tabla Two OTA)
// Llamar desde RPC/atributo ThingsBoard o timer cuando haya URL de firmware.
// =====================
#ifdef CONFIG_APP_OTA_ENABLE
bool ota_start_from_url(const char *url) {
    if (url == NULL) return false;
    esp_http_client_config_t http_cfg = {
        .url = url,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };
    esp_err_t err = esp_https_ota(&ota_cfg);
    if (err == ESP_OK) {
        esp_restart();
        return true;
    }
    ESP_LOGE(TAG, "OTA falló: %s", esp_err_to_name(err));
    return false;
}
#else
bool ota_start_from_url(const char *url) {
    (void)url;
    ESP_LOGW(TAG, "OTA no habilitado (menuconfig: APP_OTA_ENABLE y Partition Table Two OTA)");
    return false;
}
#endif

// =====================
// app_main
// =====================
void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    load_credentials_from_nvs();

    esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms = (uint32_t)WDT_TIMEOUT_S * 1000,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    ESP_ERROR_CHECK(esp_task_wdt_reconfigure(&wdt_cfg));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_wifi_event_group = xEventGroupCreate();
    init_gpio();

    // WiFi
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid, s_wifi_ssid, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, s_wifi_pass, sizeof(wifi_cfg.sta.password) - 1);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Esperando WiFi...");
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(WIFI_TIMEOUT_MS));
    if(!(bits & WIFI_CONNECTED_BIT)) {
        ESP_LOGW(TAG, "WiFi no conectado");
        return;
    }
    ESP_LOGI(TAG, "WiFi conectado, iniciando MQTT...");

    // MQTT
    init_mqtt();

    xTaskCreate(telemetry_task, "telemetry_task", 8192, NULL, 3, NULL);
    xTaskCreate(mqtt_reconnect_task, "mqtt_reconn", 3072, NULL, 4, NULL);
}
