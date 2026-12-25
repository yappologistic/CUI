/* WYSIWYG HTML Editor example: demonstrates cui_rich_editor with starter
 * templates, an optional live side-by-side HTML inspector/editor, theme
 * toggle, clipboard export and link click notifications. */
#include <cui/cui.h>
#include <cui/cui_app.h>

#include <stdio.h>
#include <string.h>

#define DOC_CAP (64 * 1024)

static const char *const doc_names[] = { "Welcome Guide", "Newsletter", "Release Notes", "Blank" };

static const char *const doc_templates[] = {
    "<h1>CUI WYSIWYG HTML Editor</h1>\n"
    "<p>Edit this document visually on the left &mdash; every change serializes into clean semantic <strong>HTML</strong> in real time. "
    "Try <em>italics</em>, <u>underline</u>, <s>strikethrough</s>, <code>inline code</code>, "
    "<span data-tone=\"info\" style=\"color: #2563eb\">theme colors</span> and "
    "<a href=\"https://github.com/yappologistic/CUI\">clickable links</a> (Ctrl+Click to show URL).</p>\n"
    "<h2>What works out of the box</h2>\n"
    "<ul>\n"
    "  <li><strong>Block styles:</strong> Paragraphs, Headings 1&ndash;3, Blockquotes, Code blocks and Horizontal rules</li>\n"
    "  <li><strong>Lists:</strong> Bulleted and numbered lists (press <code>Enter</code> on an empty item to exit)</li>\n"
    "  <li><strong>Shortcuts:</strong> <code>Ctrl+B</code>, <code>Ctrl+I</code>, <code>Ctrl+U</code>, <code>Ctrl+K</code>, <code>Ctrl+Z</code> / <code>Ctrl+Y</code>, <code>Shift+Enter</code> for <code>&lt;br&gt;</code></li>\n"
    "</ul>\n"
    "<blockquote>Good editors stay out of your way and keep the underlying markup clean and predictable.</blockquote>\n"
    "<pre><code>cui_rich_editor_result r = cui_rich_editor(ui, \"doc\", html, sizeof html,\n"
    "    .height = -1, .placeholder = \"Start writing...\");</code></pre>\n"
    "<hr>\n"
    "<p style=\"text-align: center\">Toggle <strong>Live HTML</strong> in the top bar to edit both views side by side.</p>",

    "<h1>Fieldwork Monthly &mdash; December</h1>\n"
    "<p>Hi everyone,</p>\n"
    "<p>We shipped <strong>version 1.5</strong> this week with a brand-new native WYSIWYG editor written in pure C99. "
    "Zero webviews, instant startup, and full keyboard navigation.</p>\n"
    "<h2>Highlights</h2>\n"
    "<ol>\n"
    "  <li>Native mixed-font text wrapping with exact caret positioning</li>\n"
    "  <li>Built-in HTML parser &amp; serializer with round-trip support</li>\n"
    "  <li>Integrated HTML syntax highlighting in source mode</li>\n"
    "</ol>\n"
    "<p>Read the full write-up at <a href=\"https://example.com/release-1-5\">example.com/release-1-5</a> or reply to this message with feedback.</p>",

    "<h2>Changelog &mdash; v1.5.0</h2>\n"
    "<h3>Added</h3>\n"
    "<ul>\n"
    "  <li><code>cui_rich_editor</code> component backed by a caller-owned HTML buffer</li>\n"
    "  <li>HTML &amp; XML syntax highlighting in <code>cui_code_block</code> and <code>cui_code_editor</code></li>\n"
    "</ul>\n"
    "<h3>Notes</h3>\n"
    "<p>External edits to the HTML buffer are picked up automatically on the next frame without re-parsing idle frames.</p>",

    ""
};

typedef struct {
    char html[DOC_CAP];
    int active_doc;
    unsigned doc_epoch;
    unsigned src_epoch;
    bool src_dirty;
    bool split_html;
    bool read_only;
    bool dark;
    float split_ratio;
} wysiwyg_app;

static void load_template(wysiwyg_app *a, int idx) {
    a->active_doc = idx;
    a->doc_epoch++;
    a->src_epoch++;
    a->src_dirty = false;
    snprintf(a->html, sizeof a->html, "%s", doc_templates[idx]);
}

static void frame(cui_ctx *ui, void *user) {
    wysiwyg_app *a = user;
    cui_set_theme(ui, a->dark ? CUI_THEME_DARK : CUI_THEME_LIGHT);

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = CUI_COLOR_BACKGROUND) {
        /* Top bar */
        cui_row(ui, .width = CUI_FILL, .pad_x = 16, .pad_y = 10, .gap = 10, .align = CUI_ALIGN_CENTER,
                .bg = CUI_COLOR_SURFACE) {
            cui_text(ui, CUI_ICON_NOTEBOOK_PEN "  WYSIWYG HTML", .font = CUI_FONT_MEDIUM, .size = 15, .nowrap = true);
            cui_gap(ui, 4);
            int picked = a->active_doc;
            if (cui_segmented(ui, "tpl", doc_names, 4, &picked, .size = CUI_SIZE_SM)) {
                load_template(a, picked);
            }
            cui_spacer(ui);
            cui_switch(ui, "Live HTML", &a->split_html);
            cui_switch(ui, "Read only", &a->read_only);
            if (cui_button(ui, "Copy HTML", .variant = CUI_BUTTON_OUTLINE, .size = CUI_SIZE_SM, .icon = CUI_ICON_COPY)) {
                cui_set_clipboard_text(ui, a->html);
                cui_toast(ui, "HTML copied to clipboard", .tone = CUI_TONE_SUCCESS);
            }
            if (cui_icon_button(ui, a->dark ? CUI_ICON_SUN : CUI_ICON_MOON, .tooltip = "Toggle theme")) {
                a->dark = !a->dark;
            }
        }
        cui_separator(ui);

        /* Workspace */
        cui_rich_editor_result res;
        memset(&res, 0, sizeof res);
        cui_code_editor_result src_res;
        memset(&src_res, 0, sizeof src_res);
        char doc_id[32], src_id[32];
        snprintf(doc_id, sizeof doc_id, "doc_%u", a->doc_epoch);

        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 16, .gap = 10) {
            if (a->split_html) {
                cui_split(ui, "main_split", &a->split_ratio, .min_first = 300, .min_second = 260) {
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_right = 8) {
                        res = cui_rich_editor(ui, doc_id, a->html, sizeof a->html,
                                              .height = -1, .read_only = a->read_only,
                                              .no_source_toggle = true,
                                              .placeholder = "Start writing formatted HTML...");
                    }
                    if (res.changed && a->src_dirty) {
                        a->src_epoch++;
                        a->src_dirty = false;
                    }
                    cui_split_next(ui);
                    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_left = 8, .gap = 6) {
                        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
                            cui_text(ui, "Live HTML Source", .font = CUI_FONT_MEDIUM, .size = 12,
                                     .color = CUI_COLOR_TEXT_SECONDARY);
                            cui_spacer(ui);
                            cui_badge(ui, "Two-way sync", .tone = CUI_TONE_INFO);
                        }
                        snprintf(src_id, sizeof src_id, "live_html_%u", a->src_epoch);
                        src_res = cui_code_editor(ui, src_id, a->html, sizeof a->html,
                                                  .lang = "html", .height = -1, .read_only = a->read_only,
                                                  .placeholder = "<p>HTML source...</p>");
                    }
                }
            } else {
                res = cui_rich_editor(ui, doc_id, a->html, sizeof a->html,
                                      .height = -1, .read_only = a->read_only,
                                      .autofocus = true,
                                      .placeholder = "Start writing formatted HTML...");
                if (res.changed && a->src_dirty) {
                    a->src_epoch++;
                    a->src_dirty = false;
                }
            }
        }

        if (src_res.changed) a->src_dirty = true;

        if (res.clicked_link) {
            char msg[320];
            snprintf(msg, sizeof msg, "Link clicked: %s", res.clicked_link);
            cui_toast(ui, msg, .tone = CUI_TONE_INFO);
        }
        if (res.refused || src_res.refused) {
            cui_toast(ui, "Document buffer is full", .tone = CUI_TONE_WARNING);
        }

        /* Status bar */
        cui_separator(ui);
        cui_row(ui, .width = CUI_FILL, .pad_x = 16, .pad_y = 6, .gap = 16, .align = CUI_ALIGN_CENTER,
                .bg = CUI_COLOR_SURFACE) {
            cui_textf(ui, "%d words", res.word_count);
            cui_textf(ui, "%d chars", res.char_count);
            cui_textf(ui, "%d blocks", res.block_count);
            cui_textf(ui, "%d B HTML", res.html_length);
            cui_spacer(ui);
            cui_text(ui, res.source_mode ? "Mode: HTML Source" : "Mode: Visual WYSIWYG",
                     .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        }
    }
}

int main(void) {
    static wysiwyg_app app;
    app.split_html = true;
    app.split_ratio = 0.58f;
    load_template(&app, 0);

    cui_app_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.title = "CUI - WYSIWYG HTML Editor";
    desc.width = 1180;
    desc.height = 760;
    desc.min_width = 520;
    desc.min_height = 420;
    return cui_app_run(&desc, frame, &app);
}
