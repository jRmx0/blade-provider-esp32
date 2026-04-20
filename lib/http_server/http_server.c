#include "http_server.h"

#include "sdkconfig.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include <time.h>
#include <stdio.h>
#include <string.h>

#define HTTP_SERVER_PORT 8080

static const char *TAG = "http_server";

static httpd_handle_t s_server = NULL;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *method_str(httpd_method_t m)
{
    switch (m) {
        case HTTP_GET:     return "GET";
        case HTTP_POST:    return "POST";
        case HTTP_PUT:     return "PUT";
        case HTTP_DELETE:  return "DELETE";
        case HTTP_OPTIONS: return "OPTIONS";
        default:           return "?";
    }
}

static void log_request(httpd_req_t *req)
{
    ESP_LOGI(TAG, "%s %s", method_str(req->method), req->uri);
}

static void add_cors_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, Authorization");
}

/* ------------------------------------------------------------------ */
/* Handlers                                                            */
/* ------------------------------------------------------------------ */

/* GET /health */
static esp_err_t health_get_handler(httpd_req_t *req)
{
    log_request(req);
    char timestamp[32];
    time_t now;
    struct tm tm_info;

    time(&now);
    gmtime_r(&now, &tm_info);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S.000Z", &tm_info);

    char body[160];
    snprintf(body, sizeof(body),
             "{\"status\":\"ok\",\"service\":\"%s\",\"timestamp\":\"%s\"}",
             CONFIG_HTTP_SERVICE_NAME, timestamp);

    add_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* GET /favicon.ico — silence browser auto-requests */
static esp_err_t favicon_get_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "404 Not Found");
    return httpd_resp_send(req, NULL, 0);
}

/* OPTIONS (wildcard) — CORS preflight */
static esp_err_t options_handler(httpd_req_t *req)
{
    log_request(req);
    add_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* URI table                                                           */
/* ------------------------------------------------------------------ */

static const httpd_uri_t uri_health_get = {
    .uri = "/health",
    .method = HTTP_GET,
    .handler = health_get_handler,
};

static const httpd_uri_t uri_favicon_get = {
    .uri = "/favicon.ico",
    .method = HTTP_GET,
    .handler = favicon_get_handler,
};

static const httpd_uri_t uri_options = {
    .uri = "/*",
    .method = HTTP_OPTIONS,
    .handler = options_handler,
};

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void http_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = HTTP_SERVER_PORT;
    config.uri_match_fn = httpd_uri_match_wildcard;

    ESP_LOGI(TAG, "Starting HTTP server on port %d", config.server_port);

    if (httpd_start(&s_server, &config) != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    httpd_register_uri_handler(s_server, &uri_health_get);
    httpd_register_uri_handler(s_server, &uri_favicon_get);
    httpd_register_uri_handler(s_server, &uri_options);

    ESP_LOGI(TAG, "HTTP server started — service: %s", CONFIG_HTTP_SERVICE_NAME);
}

void http_server_stop(void)
{
    if (s_server == NULL)
    {
        return;
    }
    httpd_stop(s_server);
    s_server = NULL;
    ESP_LOGI(TAG, "HTTP server stopped");
}
