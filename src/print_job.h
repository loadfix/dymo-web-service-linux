#ifndef DYMO_PRINT_JOB_H
#define DYMO_PRINT_JOB_H

#include "server.h"

#include <stdbool.h>
#include <stddef.h>

// Upper bound on LabelRecords accepted in one PrintLabel request. Each record
// is a full render plus an `lp` job; a CellarTracker batch is a handful.
#define DYMO_MAX_LABEL_RECORDS 50

// Run one /DYMO/DLS/Printing/PrintLabel request body (the raw
// application/x-www-form-urlencoded bytes) through the whole pipeline:
// form fields -> optional capture -> parse -> render -> lp.
//
// Both the plain-HTTP (mongoose) and HTTPS (libtls) listeners call this, so
// there is exactly one copy of the body-size, capture, record-count and
// cleanup logic. Returns true iff every label in the set printed.
bool print_job_run(const server_cfg_t *cfg, const char *body, size_t body_len);

#endif
