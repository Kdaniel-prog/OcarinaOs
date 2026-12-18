/* distribution/desktop/toolkit/keycap.c — running text with keycaps ("Press [Space] now"), wrapped greedily at spaces. */
#include "toolkit_private.h"
#include <string.h>

#define KEYCAP_HEIGHT_RATIO   1.7f    /* 14 px text: 24 px keycaps, as in docs/design/mockups.css */
#define KEYCAP_TEXT_RATIO     0.86f
#define KEYCAP_PADDING_RATIO  0.5f
#define KEYCAP_RADIUS         4.0f
#define KEYCAP_BOTTOM_EDGE    1.0f
#define LINE_GAP              2.0f
#define TOKEN_LIMIT           64
#define WORD_LIMIT            64      /* bytes of one word or keycap label */

typedef struct {
    const char *start;
    int         length;
    int         keycap;
    int         space_after;
    float       width;
} token_t;

typedef struct {
    toolkit_canvas_t     *canvas;
    const toolkit_text_t *text;
    int                   draw;      /* 0 while only measuring */
    float                 keycap_height, line_height, space_width;
} flow_t;

static void word_copy(const char *start, int length, char word[WORD_LIMIT]) {
    if (length >= WORD_LIMIT) length = WORD_LIMIT - 1;
    memcpy(word, start, (size_t)length);
    word[length] = 0;
}

static float run_width(const flow_t *flow, const char *start, int length, float size) {
    char run[WORD_LIMIT];
    word_copy(start, length, run);
    toolkit_text_t measured = *flow->text;
    measured.text = run;
    measured.size = size;
    measured.weight = size < flow->text->size ? TOOLKIT_WEIGHT_SEMIBOLD : flow->text->weight;
    return toolkit_text_width(flow->canvas, &measured);
}

static int tokens_split(const flow_t *flow, const char *text, token_t *tokens) {
    int count = 0;
    float key_size = flow->text->size * KEYCAP_TEXT_RATIO, padding = flow->text->size * KEYCAP_PADDING_RATIO;
    while (*text && count < TOKEN_LIMIT) {
        token_t *token = &tokens[count++];
        token->keycap = *text == '[';
        token->start = text + token->keycap;
        const char *end = token->keycap ? strchr(token->start, ']') : token->start + strcspn(token->start, " [");
        if (!end) end = token->start + strlen(token->start);
        token->length = (int)(end - token->start);
        token->width = token->keycap ? run_width(flow, token->start, token->length, key_size) + 2 * padding
                                     : run_width(flow, token->start, token->length, flow->text->size);
        text = end + (token->keycap && *end == ']');
        token->space_after = *text == ' ';
        while (*text == ' ') text++;
    }
    return count;
}

static void keycap_draw(const flow_t *flow, const token_t *token, float x, float y) {
    toolkit_canvas_t *canvas = flow->canvas;
    float size = flow->text->size * KEYCAP_TEXT_RATIO;
    toolkit_rectangle_t area = { x, y, token->width, flow->keycap_height };
    toolkit_draw_box(canvas, &(toolkit_box_t){ area, KEYCAP_RADIUS, TOOLKIT_COLOR_CARD_HOVER, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x + KEYCAP_RADIUS, y + flow->keycap_height - 2 * KEYCAP_BOTTOM_EDGE, token->width - 2 * KEYCAP_RADIUS, KEYCAP_BOTTOM_EDGE },
                                               0, TOOLKIT_COLOR_STROKE_CONTROL, NULL, 0, 0 });
    char label[WORD_LIMIT];
    word_copy(token->start, token->length, label);
    toolkit_text_t text = { label, x + flow->text->size * KEYCAP_PADDING_RATIO, y + (flow->keycap_height - toolkit_text_line_height(canvas, size)) / 2,
                            size, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &text);
}

static void word_draw(const flow_t *flow, const token_t *token, float x, float y) {
    char word[WORD_LIMIT];
    word_copy(token->start, token->length, word);
    toolkit_text_t text = *flow->text;
    text.text = word;
    text.x = x;
    text.y = y + (flow->keycap_height - toolkit_text_line_height(flow->canvas, text.size)) / 2;
    text.maximum_width = 0;
    toolkit_draw_text(flow->canvas, &text);
}

static float flow_run(toolkit_canvas_t *canvas, const toolkit_text_t *text, int draw) {
    token_t tokens[TOKEN_LIMIT];
    flow_t flow = { canvas, text, draw, text->size * KEYCAP_HEIGHT_RATIO, text->size * KEYCAP_HEIGHT_RATIO + LINE_GAP, 0 };
    flow.space_width = run_width(&flow, " ", 1, text->size);
    int count = tokens_split(&flow, text->text, tokens);
    float x = text->x, y = text->y, right = text->x + text->maximum_width;
    for (int index = 0; index < count; index++) {
        const token_t *token = &tokens[index];
        if (text->maximum_width > 0 && x > text->x && x + token->width > right) { x = text->x; y += flow.line_height; }
        if (draw && token->keycap) keycap_draw(&flow, token, x, y);
        else if (draw) word_draw(&flow, token, x, y);
        x += token->width + (token->space_after ? flow.space_width : 0);
    }
    return y + flow.line_height - text->y;
}

float toolkit_draw_text_with_keys(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    return flow_run(canvas, text, 1);
}

float toolkit_text_with_keys_height(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    return flow_run(canvas, text, 0);
}

float toolkit_text_with_keys_width(toolkit_canvas_t *canvas, const toolkit_text_t *text) {
    token_t tokens[TOKEN_LIMIT];
    flow_t flow = { canvas, text, 0, 0, 0, 0 };
    flow.space_width = run_width(&flow, " ", 1, text->size);
    int count = tokens_split(&flow, text->text, tokens);
    float width = 0;
    for (int index = 0; index < count; index++)
        width += tokens[index].width + (tokens[index].space_after && index + 1 < count ? flow.space_width : 0);
    return width;
}
