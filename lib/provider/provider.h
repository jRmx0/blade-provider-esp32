#pragma once

#include <stddef.h>

/* Initialise the provider (job store, worker task).
   Call once from app_main before starting the HTTP server. */
void provider_init(void);

/* Returns the static metadata JSON string (never NULL). */
const char *provider_get_metadata_json(void);

/* Fills out with a JSON array of algorithm name objects used by GET /:
   [{"name":"..."},...] */
void provider_get_algorithms_json(char *out, size_t len);

/* Submit a compute job parsed from a raw, NUL-terminated request body.
   Returns 0 on success; out_job_id (must be >= 38 bytes) receives the UUID.
   Returns an HTTP status code on error; out_err_code / out_err_msg get details. */
int provider_submit_job(const char  *body,
                        size_t       body_len,
                        char        *out_job_id,
                        char        *out_err_code, size_t err_code_cap,
                        char        *out_err_msg,  size_t err_msg_cap);

/* Serialise a job's current state to JSON into out_json (caller-supplied, out_len bytes).
   Returns 0 on success, 404 when job_id is unknown. */
int provider_get_job_json(const char *job_id,
                          char       *out_json, size_t out_len);
