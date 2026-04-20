#include "provider.h"

/* Include cJSON as a single-compilation-unit library.
   The source lives in include/cJSON/ which is on the compiler include path
   via `build_flags = -I include` in platformio.ini. */
#include "cJSON/cJSON.c"

/* Heap-caps-backed allocator with memory-usage tracking.
   Must be included after cJSON so the cvector macros (defined in allocator.h)
   redirect cvector's allocations to hc_malloc/hc_free. */
#include "allocator/allocator.c"

/* Dispatcher — routes API requests to algorithm implementations.
   Pulls in algo_bcd as a unity build via its own #include chain. */
#include "../dispatcher/dispatcher.c"

#include "esp_random.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>

static const char *TAG = "provider";

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

#define MAX_JOBS 8
#define JOB_ID_LEN 37 /* UUID string length (without NUL) */
#define TIMESTAMP_LEN 32
#define REQUEST_ID_MAX 128
#define ALGO_NAME_MAX 64
#define ERR_CODE_MAX 64
#define ERR_MSG_MAX 256

/* ------------------------------------------------------------------ */
/* Algorithm registry                                                  */
/* ------------------------------------------------------------------ */

typedef struct
{
    int id;
    const char *name;
} algorithm_info_t;

static const algorithm_info_t s_algorithms[] = {
    /* ── Add new algorithms here ─────────────────────────────────── */
    {1, "Boustrophedon Cellular Decomposition"},
    /* ──────────────────────────────────────────────────────────────  */
};

#define ALGORITHM_COUNT ((int)(sizeof(s_algorithms) / sizeof(s_algorithms[0])))

/* ------------------------------------------------------------------ */
/* Metadata JSON (lazily built from the dispatcher on first request)   */
/* ------------------------------------------------------------------ */

static char *s_metadata_json_cache = NULL;

/* ------------------------------------------------------------------ */
/* Job store                                                           */
/* ------------------------------------------------------------------ */

typedef enum
{
    JOB_STATUS_EMPTY = 0,
    JOB_STATUS_QUEUED,
    JOB_STATUS_RUNNING,
    JOB_STATUS_COMPLETED,
    JOB_STATUS_FAILED,
} job_status_t;

typedef struct
{
    char job_id[JOB_ID_LEN + 1];
    job_status_t status;
    int algorithm_id;
    char algorithm_name[ALGO_NAME_MAX];
    char created_at[TIMESTAMP_LEN];
    char started_at[TIMESTAMP_LEN];   /* empty until execution starts */
    char completed_at[TIMESTAMP_LEN]; /* empty until terminal state  */
    bool has_request_id;
    char request_id[REQUEST_ID_MAX];
    char error_code[ERR_CODE_MAX];
    char error_message[ERR_MSG_MAX];
    char *body;        /* heap-allocated copy of the raw request body  */
    char *result_json; /* heap-allocated dispatcher result (completed) */
} compute_job_t;

static compute_job_t s_jobs[MAX_JOBS];
static SemaphoreHandle_t s_jobs_mutex;
static QueueHandle_t s_job_queue; /* carries int slot index */

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

static void iso_timestamp(char *out, size_t len)
{
    time_t now;
    struct tm tm_info;
    time(&now);
    gmtime_r(&now, &tm_info);
    strftime(out, len, "%Y-%m-%dT%H:%M:%S.000Z", &tm_info);
}

static void generate_uuid(char *out)
{
    /* UUID v4: xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx */
    uint32_t a = esp_random();
    uint32_t b = esp_random();
    uint32_t c = esp_random();
    uint32_t d = esp_random();

    /* Set version 4 bits in b, variant 10xx bits in c */
    b = (b & 0xFFFF0FFFu) | 0x00004000u;
    c = (c & 0x3FFFFFFFu) | 0x80000000u;

    snprintf(out, JOB_ID_LEN + 1,
             "%08x-%04x-%04x-%04x-%04x%08x",
             (unsigned int)a,
             (unsigned int)((b >> 16) & 0xFFFFu),
             (unsigned int)(b & 0xFFFFu),
             (unsigned int)((c >> 16) & 0xFFFFu),
             (unsigned int)(c & 0xFFFFu),
             (unsigned int)d);
}

static const char *status_string(job_status_t s)
{
    switch (s)
    {
    case JOB_STATUS_QUEUED:
        return "queued";
    case JOB_STATUS_RUNNING:
        return "running";
    case JOB_STATUS_COMPLETED:
        return "completed";
    case JOB_STATUS_FAILED:
        return "failed";
    default:
        return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* Job slot helpers                                                    */
/* ------------------------------------------------------------------ */

/* Free heap-allocated fields and zero the slot. */
static void clear_job_slot(int slot)
{
    free(s_jobs[slot].body);
    free(s_jobs[slot].result_json);
    memset(&s_jobs[slot], 0, sizeof(s_jobs[slot]));
}

/* ------------------------------------------------------------------ */
/* Worker task                                                         */
/* ------------------------------------------------------------------ */

static void compute_worker_task(void *arg)
{
    (void)arg;
    int slot;

    for (;;)
    {
        if (xQueueReceive(s_job_queue, &slot, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }

        /* Transition to RUNNING */
        xSemaphoreTake(s_jobs_mutex, portMAX_DELAY);
        s_jobs[slot].status = JOB_STATUS_RUNNING;
        iso_timestamp(s_jobs[slot].started_at, TIMESTAMP_LEN);
        /* Take a local copy so we can run the algorithm outside the lock.
           body pointer is shared — the slot stays RUNNING so it won't be
           evicted, keeping the pointer valid for the duration of the call. */
        compute_job_t local = s_jobs[slot];
        xSemaphoreGive(s_jobs_mutex);

        /* Dispatch to the algorithm via the dispatcher */
        char *result_json = dispatch_compute_json(local.body);

        job_status_t outcome  = JOB_STATUS_COMPLETED;
        char err_code[ERR_CODE_MAX]   = {0};
        char err_msg[ERR_MSG_MAX]     = {0};

        if (result_json == NULL)
        {
            outcome = JOB_STATUS_FAILED;
            snprintf(err_code, ERR_CODE_MAX, "internal_error");
            snprintf(err_msg,  ERR_MSG_MAX,  "Dispatcher returned no result.");
        }
        else
        {
            /* Check whether the dispatcher itself returned an error JSON */
            cJSON *r = cJSON_Parse(result_json);
            const cJSON *status_node = cJSON_GetObjectItemCaseSensitive(r, "status");
            if (cJSON_IsString(status_node) &&
                strcmp(cJSON_GetStringValue(status_node), "error") == 0)
            {
                outcome = JOB_STATUS_FAILED;
                const cJSON *code_node = cJSON_GetObjectItemCaseSensitive(r, "code");
                const cJSON *msg_node  = cJSON_GetObjectItemCaseSensitive(r, "message");
                if (cJSON_IsString(code_node))
                    snprintf(err_code, ERR_CODE_MAX, "%s", cJSON_GetStringValue(code_node));
                if (cJSON_IsString(msg_node))
                    snprintf(err_msg,  ERR_MSG_MAX,  "%s", cJSON_GetStringValue(msg_node));
                dispatch_string_free(result_json);
                result_json = NULL;
            }
            cJSON_Delete(r);
        }

        /* Write outcome back */
        xSemaphoreTake(s_jobs_mutex, portMAX_DELAY);
        s_jobs[slot].status = outcome;
        s_jobs[slot].error_code[0]    = '\0';
        s_jobs[slot].error_message[0] = '\0';
        /* Free the body now that computation is done */
        free(s_jobs[slot].body);
        s_jobs[slot].body = NULL;
        if (outcome == JOB_STATUS_COMPLETED)
        {
            s_jobs[slot].result_json = result_json;
        }
        else
        {
            snprintf(s_jobs[slot].error_code,    ERR_CODE_MAX, "%s", err_code);
            snprintf(s_jobs[slot].error_message, ERR_MSG_MAX,  "%s", err_msg);
        }
        iso_timestamp(s_jobs[slot].completed_at, TIMESTAMP_LEN);
        xSemaphoreGive(s_jobs_mutex);

        ESP_LOGI(TAG, "Job %s -> %s",
                 s_jobs[slot].job_id, status_string(s_jobs[slot].status));
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void provider_init(void)
{
    memset(s_jobs, 0, sizeof(s_jobs));

    s_jobs_mutex = xSemaphoreCreateMutex();
    configASSERT(s_jobs_mutex);

    s_job_queue = xQueueCreate(MAX_JOBS, sizeof(int));
    configASSERT(s_job_queue);

    xTaskCreate(compute_worker_task, "compute_worker", 8192, NULL, 5, NULL);

    ESP_LOGI(TAG, "Provider initialised — %d algorithm(s) registered", ALGORITHM_COUNT);
}

const char *provider_get_metadata_json(void)
{
    if (s_metadata_json_cache == NULL)
    {
        s_metadata_json_cache = dispatch_metadata_json();
    }
    return s_metadata_json_cache ? s_metadata_json_cache : "{}";
}

void provider_get_algorithms_json(char *out, size_t len)
{
    int n = 0;
    n += snprintf(out + n, (size_t)n < len ? len - (size_t)n : 0, "[");
    for (int i = 0; i < ALGORITHM_COUNT; i++)
    {
        size_t rem = (size_t)n < len ? len - (size_t)n : 0;
        if (rem == 0)
            break;
        n += snprintf(out + n, rem,
                      "%s{\"name\":\"%s\"}",
                      i > 0 ? "," : "",
                      s_algorithms[i].name);
    }
    size_t rem = (size_t)n < len ? len - (size_t)n : 0;
    if (rem > 0)
    {
        snprintf(out + n, rem, "]");
    }
}

int provider_submit_job(const char *body,
                        size_t body_len,
                        char *out_job_id,
                        char *out_err_code, size_t err_code_cap,
                        char *out_err_msg, size_t err_msg_cap)
{
    /* --- Parse request body --- */
    cJSON *root = cJSON_ParseWithLength(body, body_len);
    if (!root || !cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        snprintf(out_err_code, err_code_cap, "invalid_json");
        snprintf(out_err_msg, err_msg_cap, "Request body is not valid JSON.");
        return 400;
    }

    /* algorithmId — required, must be a number */
    cJSON *algo_id_node = cJSON_GetObjectItemCaseSensitive(root, "algorithmId");
    if (!algo_id_node || !cJSON_IsNumber(algo_id_node))
    {
        cJSON_Delete(root);
        snprintf(out_err_code, err_code_cap, "missing_algorithm");
        snprintf(out_err_msg, err_msg_cap,
                 "algorithmId field is missing or not a number.");
        return 400;
    }
    int algorithm_id = (int)cJSON_GetNumberValue(algo_id_node);

    /* Resolve algorithm */
    const algorithm_info_t *algo = NULL;
    for (int i = 0; i < ALGORITHM_COUNT; i++)
    {
        if (s_algorithms[i].id == algorithm_id)
        {
            algo = &s_algorithms[i];
            break;
        }
    }
    if (!algo)
    {
        cJSON_Delete(root);
        snprintf(out_err_code, err_code_cap, "unknown_algorithm");
        snprintf(out_err_msg, err_msg_cap,
                 "algorithmId does not match any registered algorithm.");
        return 400;
    }

    /* Optional requestId */
    char request_id[REQUEST_ID_MAX] = {0};
    bool has_request_id = false;
    cJSON *req_id_node = cJSON_GetObjectItemCaseSensitive(root, "requestId");
    if (req_id_node && cJSON_IsString(req_id_node))
    {
        snprintf(request_id, REQUEST_ID_MAX, "%s",
                 cJSON_GetStringValue(req_id_node));
        has_request_id = true;
    }

    cJSON_Delete(root);

    /* --- Allocate job slot (under lock) --- */
    xSemaphoreTake(s_jobs_mutex, portMAX_DELAY);

    int slot = -1;

    /* Prefer an empty slot */
    for (int i = 0; i < MAX_JOBS; i++)
    {
        if (s_jobs[i].status == JOB_STATUS_EMPTY)
        {
            slot = i;
            break;
        }
    }
    /* Evict the first terminal (completed / failed) slot when full */
    if (slot < 0)
    {
        for (int i = 0; i < MAX_JOBS; i++)
        {
            if (s_jobs[i].status == JOB_STATUS_COMPLETED ||
                s_jobs[i].status == JOB_STATUS_FAILED)
            {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0)
    {
        xSemaphoreGive(s_jobs_mutex);
        snprintf(out_err_code, err_code_cap, "internal_error");
        snprintf(out_err_msg, err_msg_cap, "All compute job slots are occupied.");
        return 503;
    }

    /* Free any heap resources in the evicted/cleared slot */
    clear_job_slot(slot);

    compute_job_t *job = &s_jobs[slot];
    generate_uuid(job->job_id);
    job->status = JOB_STATUS_QUEUED;
    job->algorithm_id = algorithm_id;
    snprintf(job->algorithm_name, ALGO_NAME_MAX, "%s", algo->name);
    iso_timestamp(job->created_at, TIMESTAMP_LEN);
    job->has_request_id = has_request_id;
    if (has_request_id)
    {
        snprintf(job->request_id, REQUEST_ID_MAX, "%s", request_id);
    }

    /* Heap-copy the raw request body so the worker can pass it to the dispatcher */
    job->body = malloc(body_len + 1);
    if (!job->body)
    {
        clear_job_slot(slot);
        xSemaphoreGive(s_jobs_mutex);
        snprintf(out_err_code, err_code_cap, "internal_error");
        snprintf(out_err_msg,  err_msg_cap,  "Memory allocation failed.");
        return 503;
    }
    memcpy(job->body, body, body_len);
    job->body[body_len] = '\0';

    snprintf(out_job_id, JOB_ID_LEN + 1, "%s", job->job_id);

    xSemaphoreGive(s_jobs_mutex);

    /* Hand off to worker */
    xQueueSend(s_job_queue, &slot, 0);

    return 0;
}

char *provider_get_job_json(const char *job_id)
{
    xSemaphoreTake(s_jobs_mutex, portMAX_DELAY);

    /* Locate job and snapshot the fields we need */
    job_status_t status = JOB_STATUS_EMPTY;
    char job_id_buf[JOB_ID_LEN + 1]   = {0};
    char algo_name[ALGO_NAME_MAX]      = {0};
    char created_at[TIMESTAMP_LEN]     = {0};
    char started_at[TIMESTAMP_LEN]     = {0};
    char completed_at[TIMESTAMP_LEN]   = {0};
    bool has_request_id                = false;
    char request_id[REQUEST_ID_MAX]    = {0};
    char error_code[ERR_CODE_MAX]      = {0};
    char error_message[ERR_MSG_MAX]    = {0};
    char *result_snapshot              = NULL;

    for (int i = 0; i < MAX_JOBS; i++)
    {
        if (s_jobs[i].status != JOB_STATUS_EMPTY &&
            strcmp(s_jobs[i].job_id, job_id) == 0)
        {
            status         = s_jobs[i].status;
            snprintf(job_id_buf,   sizeof(job_id_buf),   "%s", s_jobs[i].job_id);
            snprintf(algo_name,    sizeof(algo_name),    "%s", s_jobs[i].algorithm_name);
            snprintf(created_at,   sizeof(created_at),   "%s", s_jobs[i].created_at);
            snprintf(started_at,   sizeof(started_at),   "%s", s_jobs[i].started_at);
            snprintf(completed_at, sizeof(completed_at), "%s", s_jobs[i].completed_at);
            has_request_id = s_jobs[i].has_request_id;
            snprintf(request_id,   sizeof(request_id),  "%s", s_jobs[i].request_id);
            snprintf(error_code,   sizeof(error_code),  "%s", s_jobs[i].error_code);
            snprintf(error_message,sizeof(error_message),"%s",s_jobs[i].error_message);
            /* Duplicate result string so we can release the mutex */
            if (s_jobs[i].result_json)
                result_snapshot = strdup(s_jobs[i].result_json);
            break;
        }
    }
    xSemaphoreGive(s_jobs_mutex);

    if (status == JOB_STATUS_EMPTY)
    {
        return NULL; /* 404 */
    }

    /* Build the fixed-size header portion */
    char header[512];
    int n = snprintf(header, sizeof(header),
                     "{\"jobId\":\"%s\",\"status\":\"%s\",\"algorithmName\":\"%s\","
                     "\"createdAt\":\"%s\"",
                     job_id_buf, status_string(status), algo_name, created_at);

    if (started_at[0] != '\0')
        n += snprintf(header + n, (int)sizeof(header) - n,
                      ",\"startedAt\":\"%s\"", started_at);
    if (completed_at[0] != '\0')
        n += snprintf(header + n, (int)sizeof(header) - n,
                      ",\"completedAt\":\"%s\"", completed_at);
    if (has_request_id)
        n += snprintf(header + n, (int)sizeof(header) - n,
                      ",\"requestId\":\"%s\"", request_id);

    /* Assemble the full response */
    char *out = NULL;
    if (status == JOB_STATUS_COMPLETED && result_snapshot)
    {
        /* header + ",\"result\":" + result_json + "}" */
        size_t total = (size_t)n + 11 + strlen(result_snapshot) + 2;
        out = malloc(total);
        if (out)
            snprintf(out, total, "%s,\"result\":%s}", header, result_snapshot);
    }
    else if (status == JOB_STATUS_FAILED)
    {
        /* 36 literal chars + up to (ERR_CODE_MAX-1) + (ERR_MSG_MAX-1) + NUL */
        char tail[ERR_CODE_MAX + ERR_MSG_MAX + 40];
        snprintf(tail, sizeof(tail),
                 ",\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",
                 error_code, error_message);
        size_t total = (size_t)n + strlen(tail) + 1;
        out = malloc(total);
        if (out)
            snprintf(out, total, "%s%s", header, tail);
    }
    else
    {
        /* queued / running — no result yet */
        size_t total = (size_t)n + 2;
        out = malloc(total);
        if (out)
            snprintf(out, total, "%s}", header);
    }

    free(result_snapshot);
    return out; /* caller must free; NULL means allocation failed */
}
