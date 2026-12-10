#include <stdio.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>

#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_wifi_types_generic.h>
#include <esp_event.h>
#include <nvs_flash.h>

#include "esp_err.h"
#include "freertos/projdefs.h"
#include "network_provisioning/manager.h"
#include "network_provisioning/scheme_ble.h"
#include "nvs.h"
#include "qrcode.h"
#include "soc/soc.h"

#include "wifi.h"
#include "nvs_component.h"


#define SALT_LENGHT									128
#define VERIFIER_LENGTH								384
#define SERVICE_NAME_LENGTH							30

#define PARTITION_NAME								"fctry"
#define NVS_NAMESPACE								"provisioning"										

#define PROV_QR_VERSION								"v1"

#define NO_BEACON_FRAME_TIMEOUT						20				// Seconds		

#define WIFI_CONNECTED_EVENT						BIT0
#define REPROVISION_EVENT							BIT1


static const char *TAG = "wifi_component";

static EventGroupHandle_t wifi_event_group;
EventGroupHandle_t prov_event_group;

static bool deliberate_disconnect;


static void retrieve_salt(char *salt, size_t *salt_length)
{
	nvs_handle_t nvs_handle;

	// Open NVS namespace
	ESP_ERROR_CHECK(nvs_open_from_partition(PARTITION_NAME, NVS_NAMESPACE, NVS_READONLY, &nvs_handle));

	// Read
	ESP_ERROR_CHECK(nvs_get_blob(nvs_handle, "salt", salt, salt_length));
}

static void retrieve_verifier(char *verifier, size_t *verifier_length)
{
	nvs_handle_t nvs_handle;

	// Open NVS namespace
	ESP_ERROR_CHECK(nvs_open_from_partition(PARTITION_NAME, NVS_NAMESPACE, NVS_READONLY, &nvs_handle));

	// Read
	ESP_ERROR_CHECK(nvs_get_blob(nvs_handle, "verifier", verifier, verifier_length));
}

static void retrieve_service_name(char *service_name, size_t *service_name_length)
{
	nvs_handle_t nvs_handle;

	// Open NVS namespace
	ESP_ERROR_CHECK(nvs_open_from_partition(PARTITION_NAME, NVS_NAMESPACE, NVS_READONLY, &nvs_handle));

	// Read
	ESP_ERROR_CHECK(nvs_get_blob(nvs_handle, "service_name", service_name, service_name_length));
}

static void initialize_nvs_partitions()
{
	/* Initialize "nvs" partition */
	esp_err_t ret = nvs_hmac_part_init(NVS_DEFAULT_PART_NAME);
	if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
		ESP_ERROR_CHECK(nvs_flash_erase_partition(NVS_DEFAULT_PART_NAME));
		nvs_hmac_part_init(NVS_DEFAULT_PART_NAME);
	}
	
	/* Initialize "fctry" partition */
	ESP_ERROR_CHECK(nvs_hmac_part_init(PARTITION_NAME));
}

/* Event handler for catching system events */
static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
	if (event_base == NETWORK_PROV_EVENT) 
	{
        switch (event_id) 
		{
	        case NETWORK_PROV_START:
	            ESP_LOGI(TAG, "Provisioning started");
	            break;
	        case NETWORK_PROV_WIFI_CRED_RECV: 
			{
	            wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
	            ESP_LOGI(TAG, "Received Wi-Fi credentials"
	                     "\n\tSSID     : %.*s\n\tPassword : %.*s",
	                     (int) sizeof(wifi_sta_cfg->ssid),
	                     (const char *) wifi_sta_cfg->ssid,
	                     (int) sizeof(wifi_sta_cfg->password),
	                     (const char *) wifi_sta_cfg->password);
	            break;
	        }
	        case NETWORK_PROV_WIFI_CRED_FAIL: 
			{
	            network_prov_wifi_sta_fail_reason_t *reason = (network_prov_wifi_sta_fail_reason_t *)event_data;
	            ESP_LOGE(TAG, "Provisioning failed!\n\tReason : %s"
	                     "\n\tPlease reset to factory and retry provisioning",
	                     (*reason == NETWORK_PROV_WIFI_STA_AUTH_ERROR) ?
	                     "Wi-Fi station authentication failed" : "Wi-Fi access-point not found");
	            // network_prov_mgr_reset_wifi_sm_state_on_failure();								TEST THIS LATER WITH A BAD WIFI PASSWORD? OR BAD QR CODE?
	            break;
	        }
	        case NETWORK_PROV_WIFI_CRED_SUCCESS:
	            ESP_LOGI(TAG, "Provisioning successful");
	            break;
	        case NETWORK_PROV_END:
	            /* De-initialize manager once provisioning is finished */
	            esp_err_t err = network_prov_mgr_deinit();											// Something has to stop the provisioning NETWORK_PROV_END. It doesn't stop automatically and trigger a de-init
	            if (err != ESP_OK) {
	                ESP_LOGE(TAG, "Failed to de-initialize provisioning manager: %s", esp_err_to_name(err));
	            }
	            break;
	        default:
	            break;
        }
    } 
	else if (event_base == WIFI_EVENT) 
	{
        switch (event_id) 
		{
        case WIFI_EVENT_STA_START:
            esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
			// Add logic for different types of events. 1. Multiple timeouts means AP has de-auth'ed this device (Maybe there's a specific error code for it)
			//wifi_err_reason_t *reason = (wifi_err_reason_t*) event_data;
            ESP_LOGI(TAG, "Disconnected. Connecting to the AP again...");
			if(!deliberate_disconnect)
			{
				esp_wifi_connect();				
			}
            break;
        default:
            break;
        }
    } 
	else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) 
	{
        ip_event_got_ip_t *event = (ip_event_got_ip_t *) event_data;
        ESP_LOGI(TAG, "Connected with IP Address:" IPSTR, IP2STR(&event->ip_info.ip));
        /* Signal main application to continue execution */
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_EVENT);
    } 
	else if (event_base == PROTOCOMM_TRANSPORT_BLE_EVENT) 
	{
        switch (event_id) 
		{
        case PROTOCOMM_TRANSPORT_BLE_CONNECTED:
            ESP_LOGI(TAG, "BLE transport: phone connected! Establishing secure session...");
            break;
        case PROTOCOMM_TRANSPORT_BLE_DISCONNECTED:
            ESP_LOGI(TAG, "BLE transport: phone disconnected!");
            break;
        default:
            break;
        }
    } 
	else if (event_base == PROTOCOMM_SECURITY_SESSION_EVENT) 
	{
        switch (event_id) 
		{
        case PROTOCOMM_SECURITY_SESSION_SETUP_OK:
            ESP_LOGI(TAG, "Secured session established!");
            break;
        case PROTOCOMM_SECURITY_SESSION_INVALID_SECURITY_PARAMS:
            ESP_LOGE(TAG, "Received invalid security parameters for establishing secure session!");
            break;
        case PROTOCOMM_SECURITY_SESSION_CREDENTIALS_MISMATCH:
            ESP_LOGE(TAG, "Received incorrect username and/or PoP for establishing secure session!");
            break;
        default:
            break;
        }
    }
}

static void wifi_init_sta(void)
{
    /* Start Wi-Fi in station mode */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
	// How often to it sends frame before a beacon timeout event. 
	esp_wifi_set_inactive_time(WIFI_IF_STA, NO_BEACON_FRAME_TIMEOUT);
	// MAYBE DISCONNECT HERE UNTIL WE GET A BEACON? SO WE DON'T JUST LOOP TRYING TO RECONNECT NON STOP?
}

/*
static void get_device_service_name(char *service_name, size_t max)
{
    uint8_t eth_mac[6];
    const char *ssid_prefix = "PROV_";
    esp_wifi_get_mac(WIFI_IF_STA, eth_mac);
    snprintf(service_name, max, "%s%02X%02X%02X",
             ssid_prefix, eth_mac[3], eth_mac[4], eth_mac[5]);
}
*/

/*
static void wifi_prov_print_qr(const char *name, const char *username, const char *pop, const char *transport)
{
    char payload[150] = {0};
	if (pop) 
	{
        snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\"" \
                 ",\"username\":\"%s\",\"pop\":\"%s\",\"transport\":\"%s\"}",
                 PROV_QR_VERSION, name, username, pop, transport);
    } 

    //TODO: Add the network protocol type to the QR code payload
    ESP_LOGI(TAG, "Scan this QR code from the provisioning application for Provisioning.");
    esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    esp_qrcode_generate(&cfg, payload);
}
*/

void wifi_task(void *arg)
{
	initialize_nvs_partitions();

    /* Initialize TCP/IP */
    ESP_ERROR_CHECK(esp_netif_init());

    /* Initialize the event loop */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_event_group = xEventGroupCreate();
	prov_event_group = xEventGroupCreate();

    /* Register our event handler for Wi-Fi, IP and Provisioning related events */
    ESP_ERROR_CHECK(esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
	ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
	ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
	
    /* Initialize Wi-Fi including netif with default config */
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

	// Retrieve salt, verifier and service_name from "fctry" NVS partition
	char salt[SALT_LENGHT] = {0};
	char verifier[VERIFIER_LENGTH] = {0};
	char service_name[SERVICE_NAME_LENGTH] = {0};
	size_t salt_length = 0;
	size_t verifier_length = 0;
	size_t service_name_length = 0;
	retrieve_salt(salt, &salt_length);
	retrieve_verifier(verifier, &verifier_length);
	retrieve_service_name(service_name, &service_name_length);
	
	network_prov_security2_params_t sec_params = {
		.salt = salt,
		.salt_len = salt_length,
		.verifier = verifier,
		.verifier_len = verifier_length
	};
	
	network_prov_mgr_config_t config = {
		/*
	    .network_prov_wifi_conn_cfg = {
	        .wifi_conn_attempts =  CONFIG_EXAMPLE_PROV_MGR_CONNECTION_CNT,
	    },
		*/ // DO I JUST RE-WRITE PASSWORD OR DO I HAVE TO SCAN AGAIN??? prob connected to prov_fail event cnt
	    .scheme = network_prov_scheme_ble,
	    .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM
	};
		
	uint8_t custom_service_uuid[] = {
	    /* LSB <---------------------------------------
	     * ---------------------------------------> MSB */
	    0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
	    0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
	};
	
	// Resets the WiFi NVS contents to nothing
	network_prov_mgr_reset_wifi_provisioning();
	
	bool provisioned = false;
	/* Let's find out if the device is provisioned */
	ESP_ERROR_CHECK(network_prov_mgr_is_wifi_provisioned(&provisioned));
	if(!provisioned)
	{
		/* Initialize the provisioning manager */
		ESP_ERROR_CHECK(network_prov_mgr_init(config));
		network_prov_scheme_ble_set_service_uuid(custom_service_uuid);
		
		ESP_LOGI(TAG, "Starting provisioning");
		/* Start provisioning service */
		ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(NETWORK_PROV_SECURITY_2, &sec_params, service_name, NULL));
	}
	else 
	{
        ESP_LOGI(TAG, "Already provisioned, starting Wi-Fi STA");
        /* We don't need the manager as device is already provisioned,
         * so let's release it's resources */
        ESP_ERROR_CHECK(network_prov_mgr_deinit());
        /* Start Wi-Fi station */
        wifi_init_sta();
    }

    /* Wait for Wi-Fi connection */
    xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_EVENT, true, true, portMAX_DELAY);
	for(;;)
	{
		memset(salt, 0, sizeof(salt));
		memset(verifier, 0, sizeof(verifier));
		memset(service_name, 0, sizeof(service_name));
		
		vTaskDelay(pdMS_TO_TICKS(10000));
		xEventGroupSetBits(prov_event_group, REPROVISION_EVENT);
		
		xEventGroupWaitBits(prov_event_group, REPROVISION_EVENT, true, true, portMAX_DELAY);
		
		retrieve_salt(salt, &salt_length);
		retrieve_verifier(verifier, &verifier_length);
		retrieve_service_name(service_name, &service_name_length);
		
		ESP_ERROR_CHECK(network_prov_mgr_init(config));
		network_prov_scheme_ble_set_service_uuid(custom_service_uuid);
		ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(NETWORK_PROV_SECURITY_2, &sec_params, service_name, NULL));
		
		xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_EVENT, true, true, portMAX_DELAY);
	}
}

void wifi_create_task()
{
	xTaskCreatePinnedToCore(wifi_task, "wifi_task", 8192, NULL, 5, NULL, APP_CPU_NUM);
}
