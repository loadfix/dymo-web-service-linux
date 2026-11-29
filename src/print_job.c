// Shared PrintLabel pipeline: form fields -> capture -> parse -> render -> lp.
//
// Rendering needs a scratch directory for the per-record PNGs. Historically
// that was the capture directory, which made payload capture a prerequisite
// for printing at all (and made --no-capture silently break printing). Now:
//
//   * capture ON  -> the job directory is the capture directory under
//                    cfg->log_dir; payloads and PNGs stay there and old
//                    captures are pruned by age.
//   * capture OFF -> the job directory is a mkdtemp() under the daemon's
//                    private tmp; it is removed once lp has the file.

#include "print_job.h"
#include "http.h"
#include "log.h"
#include "printing.h"
#include "render.h"
#include "xml_parse.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// Write body content to dir/<fname>. O_CREAT|O_EXCL|O_NOFOLLOW so we refuse
// to follow a pre-planted symlink or overwrite an existing file -- the job
// dir is freshly created so any existing name indicates tampering.
static void dump_to_file(const char *dir, const char *fname, const char *data) {
    if (!data) return;
    char path[1024];
    if (snprintf(path, sizeof(path), "%s/%s", dir, fname) >= (int)sizeof(path)) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        LOG_WARN("capture open(%s): %s", path, strerror(errno));
        return;
    }
    size_t len = strlen(data);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            LOG_WARN("capture write(%s): %s", path, strerror(errno));
            break;
        }
        off += (size_t)w;
    }
    close(fd);
}

// Remove every regular file directly inside the directory open at `dfd`,
// then remove the directory itself (named `name` relative to `parent_fd`).
// Nothing is followed: the directory is opened O_NOFOLLOW and files are
// unlinked by name relative to it, so a symlink planted inside cannot
// redirect the delete. Subdirectories are left alone (we never create any).
static void remove_job_dir_at(int parent_fd, const char *name) {
    int dfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return;
    DIR *d = fdopendir(dfd);
    if (!d) { close(dfd); return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        (void)unlinkat(dfd, e->d_name, 0);
    }
    closedir(d);  // closes dfd
    if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        LOG_WARN("rmdir %s: %s", name, strerror(errno));
    }
}

// Remove the job directory given as an absolute path.
static void remove_job_dir(const char *path) {
    char copy[1024];
    if (snprintf(copy, sizeof(copy), "%s", path) >= (int)sizeof(copy)) return;
    char *slash = strrchr(copy, '/');
    if (!slash || slash == copy) return;
    *slash = '\0';
    const char *parent = copy;
    const char *name = slash + 1;
    int pfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) return;
    remove_job_dir_at(pfd, name);
    close(pfd);
}

// Delete printlabel-* capture directories whose mtime is older than
// retention_days. Runs before each new capture, so the directory never grows
// past roughly one retention window of traffic.
static void prune_captures(const char *log_dir, int retention_days) {
    if (retention_days <= 0) return;
    int pfd = open(log_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (pfd < 0) return;
    DIR *d = fdopendir(pfd);
    if (!d) { close(pfd); return; }
    time_t cutoff = time(NULL) - (time_t)retention_days * 86400;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "printlabel-", 11) != 0) continue;
        struct stat st;
        if (fstatat(pfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (!S_ISDIR(st.st_mode)) continue;
        if (st.st_mtime >= cutoff) continue;
        remove_job_dir_at(pfd, e->d_name);
        LOG_INFO("pruned capture %s", e->d_name);
    }
    closedir(d);  // closes pfd
}

// Create <base>/printlabel-<stamp>-<micros> (0700). Returns malloc'd path.
static char *make_capture_dir(const char *base) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char stamp[64];
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);

    size_t plen = strlen(base) + 64;
    char *path = malloc(plen);
    if (!path) return NULL;
    snprintf(path, plen, "%s/printlabel-%s-%06ld", base, stamp, (long)(ts.tv_nsec / 1000));

    // "mkdir -p base" -- but report a failure that is not EEXIST so a broken
    // log dir (disk full, wrong perms) shows up in the journal.
    if (mkdir(base, 0750) != 0 && errno != EEXIST) {
        LOG_WARN("mkdir %s: %s", base, strerror(errno));
        free(path);
        return NULL;
    }
    // Per-request dirs are 0700: only the daemon reads them. Captured label
    // payloads may contain customer data (names, addresses).
    if (mkdir(path, 0700) != 0) {
        LOG_WARN("mkdir %s: %s", path, strerror(errno));
        free(path);
        return NULL;
    }
    return path;
}

// Create a throwaway job directory under the daemon's private tmp.
static char *make_scratch_dir(void) {
    const char *base = print_tmp_dir();
    char dir[512];
    if (snprintf(dir, sizeof(dir), "%s/dymo-service", base) >= (int)sizeof(dir)) return NULL;
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        LOG_ERROR("mkdir %s: %s", dir, strerror(errno));
        return NULL;
    }
    size_t plen = strlen(dir) + 32;
    char *tmpl = malloc(plen);
    if (!tmpl) return NULL;
    snprintf(tmpl, plen, "%s/jobXXXXXX", dir);
    if (!mkdtemp(tmpl)) {
        LOG_ERROR("mkdtemp(%s): %s", tmpl, strerror(errno));
        free(tmpl);
        return NULL;
    }
    return tmpl;
}

bool print_job_run(const server_cfg_t *cfg, const char *body, size_t body_len) {
    if (!body || body_len == 0) {
        LOG_WARN("PrintLabel with empty body");
        return false;
    }
    if (body_len > cfg->max_body_bytes) {
        LOG_WARN("PrintLabel body %zu bytes exceeds cap %zu", body_len, cfg->max_body_bytes);
        return false;
    }

    char *printer_name  = form_get(body, body_len, "printerName");
    char *label_xml     = form_get(body, body_len, "labelXml");
    char *print_params  = form_get(body, body_len, "printParamsXml");
    char *label_set_xml = form_get(body, body_len, "labelSetXml");

    bool capturing = cfg->capture_payloads && cfg->log_dir && *cfg->log_dir;
    char *job_dir = NULL;
    if (capturing) {
        prune_captures(cfg->log_dir, cfg->capture_retention_days);
        job_dir = make_capture_dir(cfg->log_dir);
        if (job_dir) {
            dump_to_file(job_dir, "printerName.txt", printer_name);
            dump_to_file(job_dir, "label.xml", label_xml);
            dump_to_file(job_dir, "printParams.xml", print_params);
            dump_to_file(job_dir, "labelSet.xml", label_set_xml);
            LOG_INFO("captured PrintLabel payload to %s", job_dir);
        }
    } else {
        job_dir = make_scratch_dir();
    }

    bool ok = false;
    if (label_xml && label_set_xml && job_dir) {
        label_t *label = parse_label_xml(label_xml, strlen(label_xml));
        label_set_t *set = parse_label_set_xml(label_set_xml, strlen(label_set_xml));
        if (label && set && set->n_records > DYMO_MAX_LABEL_RECORDS) {
            LOG_WARN("label set has %zu records, cap is %d; refusing",
                     set->n_records, DYMO_MAX_LABEL_RECORDS);
        } else if (label && set) {
            char **paths = NULL;
            size_t n = 0;
            if (render_all(label, set, job_dir, &paths, &n) == 0 && n > 0) {
                // Report success only if *every* label print succeeds, so the
                // browser UI reflects a printer that is offline.
                bool all_ok = true;
                for (size_t i = 0; i < n; i++) {
                    if (print_label_png(paths[i], cfg->printer_name) != 0) {
                        all_ok = false;
                    } else {
                        LOG_INFO("printed %s", paths[i]);
                    }
                    if (!capturing) unlink(paths[i]);
                    free(paths[i]);
                }
                free(paths);
                ok = all_ok;
            }
        } else {
            LOG_WARN("label XML parse failed (label=%s, set=%s)",
                     label ? "ok" : "bad", set ? "ok" : "bad");
        }
        if (label) label_free(label);
        if (set) label_set_free(set);
    } else if (!job_dir) {
        LOG_ERROR("no job directory available; cannot render");
    } else {
        LOG_WARN("PrintLabel missing labelXml or labelSetXml");
    }

    if (job_dir && !capturing) remove_job_dir(job_dir);

    free(printer_name);
    free(label_xml);
    free(print_params);
    free(label_set_xml);
    free(job_dir);
    return ok;
}
