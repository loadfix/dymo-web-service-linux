// Unit tests for src/http.c: url_decode, form_get, origin_allowed.
// Included directly so the file's functions are exercised as shipped.
#include "../src/http.c"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

static void test_form_get(void) {
    const char *b = "printerName=DYMO&labelXml=%3Clabel%2F%3E&n=a+b";
    char *p = form_get(b, strlen(b), "printerName");
    CHECK(p && strcmp(p, "DYMO") == 0); free(p);
    char *l = form_get(b, strlen(b), "labelXml");
    CHECK(l && strcmp(l, "<label/>") == 0); free(l);
    char *n = form_get(b, strlen(b), "n");
    CHECK(n && strcmp(n, "a b") == 0); free(n);
    CHECK(form_get(b, strlen(b), "missing") == NULL);
    // A truncated %-escape at end of buffer must not read past the body.
    const char *t = "k=%4";
    char *tv = form_get(t, strlen(t), "k");
    free(tv);  // just must not crash under ASan
}

static void test_origin_allowed(void) {
    const char *list = "https://www.cellartracker.com, https://example.org";
    CHECK(origin_allowed(list, "https://www.cellartracker.com", 29));
    CHECK(origin_allowed(list, "https://example.org", 19));
    // Prefix / suffix must NOT match (byte-exact, full length).
    CHECK(!origin_allowed(list, "https://www.cellartracker.co", 28));
    CHECK(!origin_allowed(list, "https://www.cellartracker.com.evil.test", 39));
    CHECK(!origin_allowed(list, "https://evil.test", 17));
    CHECK(!origin_allowed(list, "", 0));
    CHECK(!origin_allowed("", "https://example.org", 19));
    CHECK(!origin_allowed(NULL, "https://example.org", 19));
}

int main(void) {
    test_form_get();
    test_origin_allowed();
    if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
    printf("test_http: OK\n");
    return 0;
}
