/**
 * @file allocator.c
 * @brief heap_caps-backed allocator implementation.
 *
 * Every public function in this translation unit calls the static helper
 * record_op() after it completes its primary work.  record_op() queries
 * the ESP-IDF heap and appends a baseline-relative sample to the
 * internal cvector.  The reentrancy guard inside record_op() is
 * necessary because cvector_push_back may itself invoke hc_realloc,
 * which would otherwise recurse back into record_op() unboundedly.
 */
#include "allocator.h"
#include "../cvector/cvector.h"
#include <esp_heap_caps.h>
#include <string.h>

static void record_op(void);

/* --------------------------------------------------------------------------
 * Core allocators
 * -------------------------------------------------------------------------- */

void *hc_malloc(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_DEFAULT);
    record_op();
    return ptr;
}

void hc_free(void *ptr)
{
    if (ptr)
        heap_caps_free(ptr);
    record_op();
}

void *hc_calloc(size_t count, size_t size)
{
    /* heap_caps_calloc guarantees zero-filled memory, matching the
     * previous MEM_COMMIT behaviour. */
    void *ptr = heap_caps_calloc(count, size, MALLOC_CAP_DEFAULT);
    record_op();
    return ptr;
}

void *hc_realloc(void *ptr, size_t new_size)
{
    if (!ptr)
        return hc_malloc(new_size);

    void *new_ptr = heap_caps_malloc(new_size, MALLOC_CAP_DEFAULT);
    if (!new_ptr)
        return NULL;
    /* Snapshot 1 — peak: both the old and new regions are simultaneously
     * allocated, so heap usage is at its highest point. */
    record_op();

    /* heap_caps_get_allocated_size gives us the actual allocated block size
     * so we copy only what exists, capped at new_size to avoid an over-read. */
    size_t old_size = heap_caps_get_allocated_size(ptr);
    size_t copy_size = old_size < new_size ? old_size : new_size;
    memcpy(new_ptr, ptr, copy_size);
    /* Snapshot 2 — copy: the memcpy has touched every new byte. */
    record_op();

    heap_caps_free(ptr);
    /* Snapshot 3 — settle: releasing the old block trims heap usage;
     * the delta should drop back toward the pre-realloc level. */
    record_op();
    return new_ptr;
}

/* --------------------------------------------------------------------------
 * Copy + memory ops
 * -------------------------------------------------------------------------- */

void *hc_memset(void *ptr, int value, size_t size)
{
    void *result = memset(ptr, value, size);
    record_op();
    return result;
}

void *hc_memcpy(void *dst, const void *src, size_t size)
{
    void *result = memcpy(dst, src, size);
    record_op();
    return result;
}

void *hc_memmove(void *dst, const void *src, size_t size)
{
    void *result = memmove(dst, src, size);
    record_op();
    return result;
}

char *hc_strdup(const char *str)
{
    if (!str)
        return NULL;
    size_t len = strlen(str) + 1;
    char *dst = heap_caps_malloc(len, MALLOC_CAP_DEFAULT);
    if (!dst)
        return NULL;
    memcpy(dst, str, len);
    record_op(); /* combined alloc + touch */
    return dst;
}

char *hc_strndup(const char *str, size_t n)
{
    if (!str)
        return NULL;
    size_t len = strnlen(str, n);
    char *dst = heap_caps_malloc(len + 1, MALLOC_CAP_DEFAULT);
    if (!dst)
        return NULL;
    memcpy(dst, str, len);
    dst[len] = '\0';
    record_op(); /* combined alloc + touch */
    return dst;
}

/* --------------------------------------------------------------------------
 * Memory usage query
 * -------------------------------------------------------------------------- */

long get_mem_usage(void)
{
    size_t total = heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
    size_t free = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    return (long)(total - free);
}

size_t hc_get_total_heap(void)
{
    return heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
}

/* --------------------------------------------------------------------------
 * Tracking state
 * -------------------------------------------------------------------------- */

static cvector(long) g_tracking_vec = NULL;
static int g_tracking_enabled = 1;
static long g_baseline = 0;

/**
 * @brief Append a working-set snapshot to the tracking vector.
 *
 * @internal
 * Called after every allocator and memory operation.  The function is
 * a no-op when tracking is disabled.
 *
 * The static @c recording flag prevents unbounded recursion: cvector_push_back
 * may internally call hc_realloc (to grow the vector's backing region), which
 * itself calls record_op().  The guard causes the nested call to return
 * immediately, so only the outermost invocation records a sample.
 *
 * Stored value: working_set_bytes − g_baseline, or -1 on query failure.
 */
static void record_op(void)
{
    if (!g_tracking_enabled)
        return;

    static int recording = 0;
    if (recording)
        return;
    recording = 1;

    long usage = get_mem_usage();
    long value = (usage >= 0) ? (usage - g_baseline) : -1;
    cvector_push_back(g_tracking_vec, value);

    recording = 0;
}

/* --------------------------------------------------------------------------
 * Tracking API
 * -------------------------------------------------------------------------- */

void hc_tracking_enable(void) { g_tracking_enabled = 1; }
void hc_tracking_disable(void) { g_tracking_enabled = 0; }
int hc_tracking_is_enabled(void) { return g_tracking_enabled; }

void hc_tracking_set_baseline(void)
{
    long usage = get_mem_usage();
    g_baseline = (usage >= 0) ? usage : 0;
}

long hc_get_baseline(void) { return g_baseline; }

long *hc_get_tracking_data(void) { return g_tracking_vec; }
size_t hc_get_tracking_count(void) { return cvector_size(g_tracking_vec); }

long hc_get_last_tracking_value(void)
{
    size_t count = cvector_size(g_tracking_vec);
    return count > 0 ? g_tracking_vec[count - 1] : 0;
}

void hc_free_tracking_data(void)
{
    cvector_free(g_tracking_vec);
    g_tracking_vec = NULL;
}
