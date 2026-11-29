// Unit tests for src/xml_parse.c: DOCTYPE/entity rejection, numeric clamping
// (no inf/nan), paper-size clamping, and clean teardown of malformed input
// (run under ASan/LSan to catch the in-flight leaks the fix closes).
#include "../src/xml_parse.c"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

static const char *LABEL_HEAD =
    "<?xml version=\"1.0\"?><DieCutLabel><PaperOrientation>Landscape</PaperOrientation>"
    "<DrawCommands><RoundRectangle X=\"0\" Y=\"0\" Width=\"%s\" Height=\"%s\"/></DrawCommands>"
    "</DieCutLabel>";

static label_t *parse_with_paper(const char *w, const char *h) {
    char buf[512];
    snprintf(buf, sizeof(buf), LABEL_HEAD, w, h);
    return parse_label_xml(buf, strlen(buf));
}

static void test_doctype_rejected(void) {
    // A DOCTYPE with an external SYSTEM id (classic XXE shape) must abort.
    const char *xxe =
        "<?xml version=\"1.0\"?>"
        "<!DOCTYPE foo SYSTEM \"file:///etc/passwd\">"
        "<DieCutLabel></DieCutLabel>";
    label_t *l = parse_label_xml(xxe, strlen(xxe));
    CHECK(l == NULL);

    // An internal entity declaration must also abort (billion-laughs shape).
    const char *ent =
        "<?xml version=\"1.0\"?>"
        "<!DOCTYPE lolz [ <!ENTITY lol \"lol\"> ]>"
        "<DieCutLabel></DieCutLabel>";
    label_t *l2 = parse_label_xml(ent, strlen(ent));
    CHECK(l2 == NULL);
}

static void test_numeric_clamp(void) {
    // "inf"/"nan" must not reach lround(); they fall back / clamp to finite.
    label_t *l = parse_with_paper("inf", "nan");
    CHECK(l != NULL);
    if (l) {
        CHECK(isfinite(l->paper_w_twips) && isfinite(l->paper_h_twips));
        CHECK(l->paper_w_twips <= DYMO_MAX_PAPER_TWIPS);
        CHECK(l->paper_h_twips <= DYMO_MAX_PAPER_TWIPS);
        label_free(l);
    }
    // An absurd size is clamped down, not honoured.
    label_t *big = parse_with_paper("9999999", "9999999");
    CHECK(big != NULL);
    if (big) {
        CHECK(big->paper_w_twips <= DYMO_MAX_PAPER_TWIPS);
        CHECK(big->paper_h_twips <= DYMO_MAX_PAPER_TWIPS);
        label_free(big);
    }
}

static void test_malformed_no_leak(void) {
    // Truncated mid-object: exercises the in-flight free path. ASan/LSan is
    // the real assertion here; the return value may be NULL or a partial tree.
    const char *trunc =
        "<?xml version=\"1.0\"?><DieCutLabel><ObjectInfo><TextObject>"
        "<Name>x</Name><Element><String>hello";
    label_t *l = parse_label_xml(trunc, strlen(trunc));
    if (l) label_free(l);

    const char *trunc_set =
        "<?xml version=\"1.0\"?><Labels><LabelRecord><ObjectData Name=\"T\">v";
    label_set_t *s = parse_label_set_xml(trunc_set, strlen(trunc_set));
    if (s) label_set_free(s);
}

int main(void) {
    test_doctype_rejected();
    test_numeric_clamp();
    test_malformed_no_leak();
    if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
    printf("test_xml: OK\n");
    return 0;
}
