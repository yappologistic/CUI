/* Closeable tabs: the close button reports the tab without changing the selection. */
#include <cui/cui.h>
#include <stdio.h>
#include <string.h>

static int checks, failed;
#define CHECK(condition) do { checks++; if (!(condition)) { failed++; \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); } } while (0)

static const char *const two_tabs[2] = { "Connections", "Serial" };
static const char *const one_tab[1] = { "Connections" };
static const bool closable[2] = { true, true };
static int index_, closed;
static cui_id strip_id;

typedef void (*build_fn)(cui_ctx *ui, void *user);

static void frame(cui_ctx *ui, build_fn build, void *user) {
    cui_begin_frame(ui, 1.0f / 60);
    build(ui, user);
    cui_end_frame(ui);
}

static void click(cui_ctx *ui, build_fn build, void *user, float x, float y) {
    cui_input_mouse_move(ui, x, y);
    frame(ui, build, user);
    cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
    frame(ui, build, user);
    cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    frame(ui, build, user);
}

static void build_two(cui_ctx *ui, void *user) {
    bool closable_both = user != NULL;
    cui_column(ui, .pad = 24) {
        cui_tabs(ui, "sessions", two_tabs, 2, &index_,
                 .closable = closable_both ? closable : NULL,
                 .closed = closable_both ? &closed : NULL, .size = CUI_SIZE_SM);
        strip_id = cui_last_id(ui);
    }
}

static void build_one(cui_ctx *ui, void *user) {
    (void)user;
    cui_column(ui, .pad = 24) {
        cui_tabs(ui, "sessions", one_tab, 1, &index_,
                 .closable = closable, .closed = &closed, .size = CUI_SIZE_SM);
        strip_id = cui_last_id(ui);
    }
}

/* the close button sits at the last tab's right end: item right padding (10) plus
 * half of the 22-logical-px close square lands near strip.right - 20 */
static float close_x(cui_ctx *ui) {
    cui_rect strip = cui_get_rect(ui, strip_id);
    return strip.x + strip.w - 20;
}
static float strip_mid_x(cui_ctx *ui) { cui_rect strip = cui_get_rect(ui, strip_id); return strip.x + 25; }
static float mid_y(cui_ctx *ui) { cui_rect strip = cui_get_rect(ui, strip_id); return strip.y + strip.h / 2; }

/* clicking the close button reports the tab without selecting it */
static void test_close_does_not_select(void) {
    cui_ctx *ui = cui_create(NULL);
    cui_set_viewport(ui, 400, 300, 1);
    index_ = 0; closed = -1;
    frame(ui, build_two, (void *)1);
    cui_rect strip = cui_get_rect(ui, strip_id);
    CHECK(strip.w > 0);
    click(ui, build_two, (void *)1, close_x(ui), mid_y(ui));
    CHECK(closed == 1);
    CHECK(index_ == 0);
    /* a plain click on the second tab's body selects it and reports no close */
    click(ui, build_two, (void *)1, strip.x + strip.w - 60, mid_y(ui));
    CHECK(closed == -1 && index_ == 1);
    cui_destroy(ui);
}

/* repeated close clicks on the same tab are each reported */
static void test_repeat_close_click(void) {
    cui_ctx *ui = cui_create(NULL);
    cui_set_viewport(ui, 400, 300, 1);
    index_ = 0; closed = -1;
    frame(ui, build_one, NULL);
    click(ui, build_one, NULL, close_x(ui), mid_y(ui));
    CHECK(closed == 0);
    click(ui, build_one, NULL, close_x(ui), mid_y(ui));
    CHECK(closed == 0);
    /* and the selection never moved */
    CHECK(index_ == 0);
    cui_destroy(ui);
}

/* the app removes the closed tab from its list; the next close reports the new last tab */
static void test_close_last_then_next(void) {
    cui_ctx *ui = cui_create(NULL);
    cui_set_viewport(ui, 400, 300, 1);
    index_ = 0; closed = -1;
    frame(ui, build_two, (void *)1);
    click(ui, build_two, (void *)1, close_x(ui), mid_y(ui));
    CHECK(closed == 1);
    /* the app drops the closed tab from its list: one tab remains */
    frame(ui, build_one, NULL);
    click(ui, build_one, NULL, close_x(ui), mid_y(ui));
    CHECK(closed == 0);
    /* and the selection stayed where it was */
    CHECK(index_ == 0);
    cui_destroy(ui);
}

/* clicking a tab's body selects it and reports no close */
static void test_click_tab_selects(void) {
    cui_ctx *ui = cui_create(NULL);
    cui_set_viewport(ui, 400, 300, 1);
    index_ = 1; closed = -1;
    frame(ui, build_two, (void *)1);
    cui_rect strip = cui_get_rect(ui, strip_id);
    click(ui, build_two, (void *)1, strip_mid_x(ui), mid_y(ui));
    CHECK(index_ == 0 && closed == -1);
    /* and back to the second tab: a click on its body selects it */
    click(ui, build_two, (void *)1, strip.x + strip.w - 60, mid_y(ui));
    CHECK(index_ == 1 && closed == -1);
    cui_destroy(ui);
}

/* without `closable` nothing is drawn and a body click just selects */
static void test_without_closable(void) {
    cui_ctx *ui = cui_create(NULL);
    cui_set_viewport(ui, 400, 300, 1);
    index_ = 0; closed = -1;
    frame(ui, build_two, NULL);
    click(ui, build_two, NULL, close_x(ui), mid_y(ui));
    CHECK(closed == -1 && index_ == 1);
    cui_destroy(ui);
}

int main(void) {
    test_close_does_not_select();
    test_repeat_close_click();
    test_close_last_then_next();
    test_click_tab_selects();
    test_without_closable();
    fprintf(stderr, "%s\n", failed ? "FAILED" : "OK");
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
