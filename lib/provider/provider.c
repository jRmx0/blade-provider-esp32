#include "provider.h"

/* Include cJSON as a single-compilation-unit library.
   The source lives in include/cJSON/ which is on the compiler include path
   via `build_flags = -I include` in platformio.ini. */
#include "cJSON/cJSON.c"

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
    {1, "Placeholder Algorithm"},
    /* ──────────────────────────────────────────────────────────────  */
};

#define ALGORITHM_COUNT ((int)(sizeof(s_algorithms) / sizeof(s_algorithms[0])))

/* ------------------------------------------------------------------ */
/* Metadata JSON (static compile-time constant)                        */
/*                                                                     */
/* All 18 point-vertex attributes are present for the Line layer, and  */
/* all 8 line-edge/arrow attributes. null defaultValues are JSON null. */
/* ------------------------------------------------------------------ */

static const char s_metadata_json[] =
    "{"
    "\"algorithms\":["
    "{"
    "\"id\":1,"
    "\"name\":\"Placeholder Algorithm\","
    "\"parameters\":["
    "{"
    "\"id\":1,"
    "\"name\":\"spacing\","
    "\"paramType\":\"Decimal\","
    "\"defaultValue\":\"15\","
    "\"minValue\":0,"
    "\"section\":\"General\""
    "}"
    "],"
    "\"layers\":["
    "{"
    "\"id\":1,"
    "\"computeLayer\":\"segments\","
    "\"name\":\"Coverage Path\","
    "\"layerType\":\"Line\","
    "\"style\":{"
    "\"generalStyleAttributes\":["
    "{\"key\":\"Visible\",\"styleType\":\"Boolean\",\"defaultValue\":\"true\"},"
    "{\"key\":\"Z-Index\",\"styleType\":\"Integer\",\"defaultValue\":\"100\"}"
    "],"
    "\"pointStyleAttributes\":["
    "{\"key\":\"Point Shape\",\"styleType\":\"PointShapeEnum\",\"defaultValue\":\"circle\"},"
    "{\"key\":\"Point Radius\",\"styleType\":\"Pixels\",\"defaultValue\":\"4\"},"
    "{\"key\":\"Point Overlap Spacing\",\"styleType\":\"Pixels\",\"defaultValue\":null},"
    "{\"key\":\"Point Overlap Layout\",\"styleType\":\"OverlapLayoutEnum\",\"defaultValue\":null},"
    "{\"key\":\"Point Border Color\",\"styleType\":\"Color\",\"defaultValue\":null},"
    "{\"key\":\"Point Border Width\",\"styleType\":\"Pixels\",\"defaultValue\":null},"
    "{\"key\":\"Point Border Style\",\"styleType\":\"StrokeStyleEnum\",\"defaultValue\":null},"
    "{\"key\":\"Point Fill Color\",\"styleType\":\"Color\",\"defaultValue\":\"#60a5fa\"},"
    "{\"key\":\"Point ID Color\",\"styleType\":\"Color\",\"defaultValue\":null},"
    "{\"key\":\"Point ID Font Size\",\"styleType\":\"Pixels\",\"defaultValue\":null},"
    "{\"key\":\"Point ID Font Weight\",\"styleType\":\"FontWeightEnum\",\"defaultValue\":null},"
    "{\"key\":\"Point ID Placement\",\"styleType\":\"PlacementEnum\",\"defaultValue\":null},"
    "{\"key\":\"Point ID Offset\",\"styleType\":\"Pixels\",\"defaultValue\":null},"
    "{\"key\":\"Point Label Color\",\"styleType\":\"Color\",\"defaultValue\":null},"
    "{\"key\":\"Point Label Font Size\",\"styleType\":\"Pixels\",\"defaultValue\":null},"
    "{\"key\":\"Point Label Font Weight\",\"styleType\":\"FontWeightEnum\",\"defaultValue\":null},"
    "{\"key\":\"Point Label Placement\",\"styleType\":\"PlacementEnum\",\"defaultValue\":null},"
    "{\"key\":\"Point Label Offset\",\"styleType\":\"Pixels\",\"defaultValue\":null}"
    "],"
    "\"lineStyleAttributes\":["
    "{\"key\":\"Line Edge Color\",\"styleType\":\"Color\",\"defaultValue\":\"#60a5fa\"},"
    "{\"key\":\"Line Edge Width\",\"styleType\":\"Pixels\",\"defaultValue\":\"2\"},"
    "{\"key\":\"Line Edge Style\",\"styleType\":\"StrokeStyleEnum\",\"defaultValue\":\"solid\"},"
    "{\"key\":\"Line Arrow Start\",\"styleType\":\"LineArrowStartEnum\",\"defaultValue\":null},"
    "{\"key\":\"Line Arrow End\",\"styleType\":\"LineArrowEndEnum\",\"defaultValue\":null},"
    "{\"key\":\"Line Arrow Mid\",\"styleType\":\"LineArrowMidEnum\",\"defaultValue\":null},"
    "{\"key\":\"Line Arrow Mid Spacing\",\"styleType\":\"Pixels\",\"defaultValue\":null},"
    "{\"key\":\"Line Arrow Size\",\"styleType\":\"Pixels\",\"defaultValue\":null}"
    "]"
    "}"
    "}"
    "]"
    "}"
    "]"
    "}";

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
/* Algorithm stubs — wire up real implementations here                */
/* ------------------------------------------------------------------ */

/*
 * placeholder_algorithm_run
 * ─────────────────────────
 * Called by the worker task while the job is in RUNNING state.
 * The function must set job->status to JOB_STATUS_COMPLETED or
 * JOB_STATUS_FAILED before returning, then fill the respective fields:
 *
 *   Completed: nothing extra (result is built from empty stubs for now).
 *   Failed:    fill job->error_code and job->error_message.
 *
 * When wiring in a real algorithm, replace this body or dispatch to the
 * appropriate implementation based on job->algorithm_id.
 */
static void placeholder_algorithm_run(compute_job_t *job)
{
    /* TODO: dispatch to real algorithm implementation based on job->algorithm_id.
       Available inputs (already copied into *job at call time):
         job->algorithm_id, job->algorithm_name, job->request_id / has_request_id.
       The full request body (environment + parameters) is not stored here;
       extend compute_job_t and provider_submit_job() to persist it as needed. */

    /* Stub: succeed immediately with empty path plan. */
    job->status = JOB_STATUS_COMPLETED;

    /* Example failure path (uncomment to test):
    snprintf(job->error_code,    ERR_CODE_MAX, "not_implemented");
    snprintf(job->error_message, ERR_MSG_MAX,
             "Compute path is not yet wired. Validation passed, stub only.");
    job->status = JOB_STATUS_FAILED;
    */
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
        /* Take a local copy so we can run the algorithm outside the lock */
        compute_job_t local = s_jobs[slot];
        xSemaphoreGive(s_jobs_mutex);

        /* Default outcome before calling algorithm */
        local.status = JOB_STATUS_COMPLETED;

        /* Run the algorithm (placeholder or real) */
        placeholder_algorithm_run(&local);

        /* Write outcome back */
        xSemaphoreTake(s_jobs_mutex, portMAX_DELAY);
        s_jobs[slot].status = local.status;
        s_jobs[slot].error_code[0] = '\0';
        s_jobs[slot].error_message[0] = '\0';
        if (local.status == JOB_STATUS_FAILED)
        {
            snprintf(s_jobs[slot].error_code, ERR_CODE_MAX, "%s", local.error_code);
            snprintf(s_jobs[slot].error_message, ERR_MSG_MAX, "%s", local.error_message);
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
    return s_metadata_json;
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

    compute_job_t *job = &s_jobs[slot];
    memset(job, 0, sizeof(*job));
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

    snprintf(out_job_id, JOB_ID_LEN + 1, "%s", job->job_id);

    xSemaphoreGive(s_jobs_mutex);

    /* Hand off to worker */
    xQueueSend(s_job_queue, &slot, 0);

    return 0;
}

int provider_get_job_json(const char *job_id,
                          char *out_json, size_t out_len)
{
    xSemaphoreTake(s_jobs_mutex, portMAX_DELAY);
    compute_job_t job;
    bool found = false;
    for (int i = 0; i < MAX_JOBS; i++)
    {
        if (s_jobs[i].status != JOB_STATUS_EMPTY &&
            strcmp(s_jobs[i].job_id, job_id) == 0)
        {
            job = s_jobs[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_jobs_mutex);

    if (!found)
    {
        return 404;
    }

    int n = 0;

#define APPEND(...)                                               \
    do                                                            \
    {                                                             \
        int _r = (int)out_len - n;                                \
        if (_r > 0)                                               \
            n += snprintf(out_json + n, (size_t)_r, __VA_ARGS__); \
    } while (0)

    APPEND("{\"jobId\":\"%s\",\"status\":\"%s\",\"algorithmName\":\"%s\","
           "\"createdAt\":\"%s\"",
           job.job_id, status_string(job.status),
           job.algorithm_name, job.created_at);

    if (job.started_at[0] != '\0')
    {
        APPEND(",\"startedAt\":\"%s\"", job.started_at);
    }
    if (job.completed_at[0] != '\0')
    {
        APPEND(",\"completedAt\":\"%s\"", job.completed_at);
    }
    if (job.has_request_id)
    {
        APPEND(",\"requestId\":\"%s\"", job.request_id);
    }

    if (job.status == JOB_STATUS_COMPLETED)
    {
        APPEND(",\"result\":{"
               "\"coveragePathPlan\":{\"segments\":[]},"
               "\"debug\":{\"layers\":[]}"
               "}");
    }
    else if (job.status == JOB_STATUS_FAILED)
    {
        APPEND(",\"error\":{\"code\":\"%s\",\"message\":\"%s\"}",
               job.error_code, job.error_message);
    }

    APPEND("}");

#undef APPEND

    return 0;
}
