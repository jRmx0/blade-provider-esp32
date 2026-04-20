#include "http_server.h"
#include "provider.h"

#include "sdkconfig.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include <time.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define HTTP_SERVER_PORT 8080
#define COMPUTE_BODY_MAX 8192 /* max accepted POST /compute body (bytes) */

static const char *TAG = "http_server";

static httpd_handle_t s_server = NULL;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *method_str(httpd_method_t m)
{
    switch (m)
    {
    case HTTP_GET:
        return "GET";
    case HTTP_POST:
        return "POST";
    case HTTP_PUT:
        return "PUT";
    case HTTP_DELETE:
        return "DELETE";
    case HTTP_OPTIONS:
        return "OPTIONS";
    default:
        return "?";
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

static void send_json_error(httpd_req_t *req,
                            const char *http_status,
                            const char *code,
                            const char *message)
{
    char body[384];
    snprintf(body, sizeof(body),
             "{\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",
             code, message);
    add_cors_headers(req);
    httpd_resp_set_status(req, http_status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------ */
/* Handlers                                                            */
/* ------------------------------------------------------------------ */

/* GET / — service discovery */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    log_request(req);

    char algorithms[256];
    provider_get_algorithms_json(algorithms, sizeof(algorithms));

    char body[512];
    snprintf(body, sizeof(body),
             "{\"service\":\"%s\","
             "\"endpoints\":{"
             "\"health\":\"/health\","
             "\"metadata\":\"/metadata\","
             "\"compute\":\"/compute\","
             "\"computeStatus\":\"/compute/:jobId\""
             "},"
             "\"algorithms\":%s"
             "}",
             CONFIG_HTTP_SERVICE_NAME,
             algorithms);

    add_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* GET /health — liveness check */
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

/* GET /metadata — algorithm metadata & parameter schemas */
static esp_err_t metadata_get_handler(httpd_req_t *req)
{
    log_request(req);
    add_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, provider_get_metadata_json(), HTTPD_RESP_USE_STRLEN);
}

/* POST /compute — submit a compute job */
static esp_err_t compute_post_handler(httpd_req_t *req)
{
    log_request(req);

    int body_len = req->content_len;
    if (body_len <= 0 || body_len > COMPUTE_BODY_MAX)
    {
        send_json_error(req, "400 Bad Request",
                        "invalid_json",
                        "Request body is missing or exceeds the size limit.");
        return ESP_OK;
    }

    char *body = malloc((size_t)body_len + 1);
    if (!body)
    {
        send_json_error(req, "503 Service Unavailable",
                        "internal_error", "Memory allocation failed.");
        return ESP_OK;
    }

    /* Receive full body (may arrive in multiple chunks) */
    int received = 0;
    while (received < body_len)
    {
        int chunk = httpd_req_recv(req, body + received, (size_t)(body_len - received));
        if (chunk <= 0)
        {
            free(body);
            send_json_error(req, "400 Bad Request",
                            "invalid_json", "Failed to read request body.");
            return ESP_OK;
        }
        received += chunk;
    }
    body[received] = '\0';

    char job_id[38];
    char err_code[64];
    char err_msg[256];

    int rc = provider_submit_job(body, (size_t)received,
                                 job_id,
                                 err_code, sizeof(err_code),
                                 err_msg, sizeof(err_msg));
    free(body);

    add_cors_headers(req);
    httpd_resp_set_type(req, "application/json");

    if (rc != 0)
    {
        char resp[384];
        snprintf(resp, sizeof(resp),
                 "{\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",
                 err_code, err_msg);
        httpd_resp_set_status(req, rc == 400 ? "400 Bad Request"
                                             : "503 Service Unavailable");
        return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    }

    /* Build 202 response */
    char timestamp[32];
    time_t now;
    struct tm tm_info;
    time(&now);
    gmtime_r(&now, &tm_info);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S.000Z", &tm_info);

    char host[64] = "localhost:8080";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));

    char resp[384];
    snprintf(resp, sizeof(resp),
             "{\"jobId\":\"%s\",\"status\":\"queued\",\"createdAt\":\"%s\","
             "\"pollUrl\":\"http://%s/compute/%s\"}",
             job_id, timestamp, host, job_id);

    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

/* GET /compute/:jobId — poll job status */
static esp_err_t compute_status_get_handler(httpd_req_t *req)
{
    log_request(req);

    /* Extract jobId from URI: /compute/<jobId> */
    static const char prefix[] = "/compute/";
    const char *job_id = req->uri + sizeof(prefix) - 1;

    if (job_id[0] == '\0')
    {
        send_json_error(req, "404 Not Found",
                        "not_found", "Route does not exist.");
        return ESP_OK;
    }

    char *json = provider_get_job_json(job_id);

    add_cors_headers(req);
    httpd_resp_set_type(req, "application/json");

    if (json == NULL)
    {
        httpd_resp_set_status(req, "404 Not Found");
        return httpd_resp_send(req,
                               "{\"error\":{\"code\":\"job_not_found\","
                               "\"message\":\"No job exists for the given ID.\"}}",
                               HTTPD_RESP_USE_STRLEN);
    }

    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

/* GET /favicon.ico — silence browser auto-requests */
static esp_err_t favicon_get_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "404 Not Found");
    return httpd_resp_send(req, NULL, 0);
}

/* OPTIONS wildcard — CORS preflight for all routes */
static esp_err_t options_handler(httpd_req_t *req)
{
    log_request(req);
    add_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Custom error handlers                                               */
/* ------------------------------------------------------------------ */

static esp_err_t not_found_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    send_json_error(req, "404 Not Found",
                    "not_found", "Route does not exist.");
    return ESP_OK;
}

static esp_err_t method_not_allowed_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    send_json_error(req, "405 Method Not Allowed",
                    "method_not_allowed", "HTTP method not allowed for this route.");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* URI table (registration order matters — specific before wildcard)  */
/* ------------------------------------------------------------------ */

static const httpd_uri_t uri_root_get = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = root_get_handler,
};

static const httpd_uri_t uri_health_get = {
    .uri = "/health",
    .method = HTTP_GET,
    .handler = health_get_handler,
};

static const httpd_uri_t uri_metadata_get = {
    .uri = "/metadata",
    .method = HTTP_GET,
    .handler = metadata_get_handler,
};

static const httpd_uri_t uri_compute_post = {
    .uri = "/compute",
    .method = HTTP_POST,
    .handler = compute_post_handler,
};

static const httpd_uri_t uri_compute_status_get = {
    .uri = "/compute/*",
    .method = HTTP_GET,
    .handler = compute_status_get_handler,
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
    config.max_uri_handlers = 16;
    config.stack_size = 8192;

    ESP_LOGI(TAG, "Starting HTTP server on port %d", config.server_port);

    if (httpd_start(&s_server, &config) != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    /* Specific routes first, wildcards last */
    httpd_register_uri_handler(s_server, &uri_root_get);
    httpd_register_uri_handler(s_server, &uri_health_get);
    httpd_register_uri_handler(s_server, &uri_metadata_get);
    httpd_register_uri_handler(s_server, &uri_compute_post);
    httpd_register_uri_handler(s_server, &uri_compute_status_get);
    httpd_register_uri_handler(s_server, &uri_favicon_get);
    httpd_register_uri_handler(s_server, &uri_options);

    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found_handler);
    httpd_register_err_handler(s_server, HTTPD_405_METHOD_NOT_ALLOWED, method_not_allowed_handler);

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
