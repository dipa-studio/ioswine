/*
 * keyboard_i18n_test.c - Host unit tests for international UTF-16 offsets,
 * marked composition (commit & cancel), combining marks, surrogate-pair
 * emoji, RTL Arabic/Hebrew, and keyboard.c boundary/pool regressions.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keyboard.h"
#include "present.h"
#include "protocol.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* UTF-16-aware mock UITextInput runtime                              */
/* ------------------------------------------------------------------ */

#define KIND_CLASS 1
#define KIND_NSSTRING 2
#define KIND_TEXT_INPUT 3
#define KIND_DELEGATE 4

typedef struct {
    int kind;
} mock_obj_t;

typedef struct {
    int kind;
    const char *name;
} mock_class_t;

typedef struct {
    int kind;
    char buf[16385];
    size_t len;
} mock_nsstring_t;

typedef struct {
    int kind;
    int should_return_ret;
    int should_return_calls;
    void *last_field;
} mock_delegate_t;

typedef struct {
    int kind;
    int is_first_responder;
    int is_textfield;
    int supports_marked_range;
    int secure;
    int64_t keyboard_type;
    int64_t return_key_type;
    mock_delegate_t *delegate;
    uint64_t last_control_events;
    int control_action_calls;
    char committed[20480];
    size_t committed_len;
    size_t committed_u16;
    char marked[20480];
    size_t marked_len;
    size_t marked_u16;
    size_t marked_sel_loc;
    size_t marked_sel_len;
    int has_marked;
    int insert_calls;
    int set_marked_calls;
    int set_marked_nil_calls;
    int unmark_calls;
    int delete_calls;
} mock_text_input_t;

static mock_class_t g_cls_nsstring = { KIND_CLASS, "NSString" };
static mock_class_t g_cls_responder = { KIND_CLASS, "UIResponder" };
static mock_class_t g_cls_textfield = { KIND_CLASS, "UITextField" };
static mock_nsstring_t g_ns_pool[8];
static int g_ns_next;
static int g_fail_nsstring;

static mock_text_input_t g_field_a;
static mock_text_input_t g_field_b;
static mock_delegate_t g_delegate;

static int g_sel_responds;
static int g_sel_is_kind_of_class;
static int g_sel_has_text;
static int g_sel_insert_text;
static int g_sel_delete_backward;
static int g_sel_set_marked;
static int g_sel_unmark;
static int g_sel_marked_text_range;
static int g_sel_delegate;
static int g_sel_text_field_should_return;
static int g_sel_send_actions;
static int g_sel_secure;
static int g_sel_keyboard_type;
static int g_sel_return_key;
static int g_sel_string_utf8;
static int g_sel_resign;
static int g_sel_become;

static int g_pool_depth;
static int g_pool_pushes;
static int g_pool_pops;
static int g_allocs_outside_pool;

static uint32_t g_kb_last_show;
static uint32_t g_kb_last_traits;
static int g_kb_req_count;

/* Compute exact UTF-16 code-unit count of a validated UTF-8 buffer. */
static size_t ref_utf16_len(const char *s, size_t len) {
    size_t i = 0, u16 = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i += 1; u16 += 1; }
        else if ((c & 0xE0) == 0xC0) { i += 2; u16 += 1; }
        else if ((c & 0xF0) == 0xE0) { i += 3; u16 += 1; }
        else { i += 4; u16 += 2; }
    }
    return u16;
}

static void pop_last_scalar(char *buf, size_t *len, size_t *u16) {
    if (*len == 0) return;
    size_t n = *len;
    while (n > 1 && (((unsigned char)buf[n - 1]) & 0xC0) == 0x80) n--;
    size_t char_bytes = *len - (n - 1);
    *len = n - 1;
    buf[*len] = '\0';
    size_t dec = (char_bytes == 4) ? 2 : 1;
    *u16 = (*u16 >= dec) ? (*u16 - dec) : 0;
}

static size_t field_cursor_u16(const mock_text_input_t *f) {
    return f->committed_u16 + (f->has_marked ? f->marked_sel_loc : 0);
}

static void *mock_objc_getClass(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "NSString") == 0) return &g_cls_nsstring;
    if (strcmp(name, "UIResponder") == 0) return &g_cls_responder;
    if (strcmp(name, "UITextField") == 0) return &g_cls_textfield;
    return NULL;
}

static void *mock_sel_registerName(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "respondsToSelector:") == 0) return &g_sel_responds;
    if (strcmp(name, "isKindOfClass:") == 0) return &g_sel_is_kind_of_class;
    if (strcmp(name, "hasText") == 0) return &g_sel_has_text;
    if (strcmp(name, "insertText:") == 0) return &g_sel_insert_text;
    if (strcmp(name, "deleteBackward") == 0) return &g_sel_delete_backward;
    if (strcmp(name, "setMarkedText:selectedRange:") == 0) return &g_sel_set_marked;
    if (strcmp(name, "unmarkText") == 0) return &g_sel_unmark;
    if (strcmp(name, "markedTextRange") == 0) return &g_sel_marked_text_range;
    if (strcmp(name, "delegate") == 0) return &g_sel_delegate;
    if (strcmp(name, "textFieldShouldReturn:") == 0) return &g_sel_text_field_should_return;
    if (strcmp(name, "sendActionsForControlEvents:") == 0) return &g_sel_send_actions;
    if (strcmp(name, "isSecureTextEntry") == 0) return &g_sel_secure;
    if (strcmp(name, "keyboardType") == 0) return &g_sel_keyboard_type;
    if (strcmp(name, "returnKeyType") == 0) return &g_sel_return_key;
    if (strcmp(name, "stringWithUTF8String:") == 0) return &g_sel_string_utf8;
    if (strcmp(name, "resignFirstResponder") == 0) return &g_sel_resign;
    if (strcmp(name, "becomeFirstResponder") == 0) return &g_sel_become;
    return NULL;
}

static void *mock_pool_push(void) {
    g_pool_depth++;
    g_pool_pushes++;
    return (void *)(uintptr_t)(0x5000 + g_pool_depth);
}

static void mock_pool_pop(void *p) {
    (void)p;
    CHECK(g_pool_depth > 0);
    g_pool_depth--;
    g_pool_pops++;
}

static void *mock_objc_msgSend(void *obj, void *sel, void *arg1, void *arg2, void *arg3) {
    mock_obj_t *o = (mock_obj_t *)obj;
    if (sel == &g_sel_responds) {
        if (!o) return NULL;
        if (o->kind == KIND_CLASS) {
            mock_class_t *c = (mock_class_t *)obj;
            if (strcmp(c->name, "NSString") == 0 && arg1 == &g_sel_string_utf8)
                return (void *)(uintptr_t)1;
            return NULL;
        }
        if (o->kind == KIND_TEXT_INPUT) {
            mock_text_input_t *f = (mock_text_input_t *)obj;
            if (arg1 == &g_sel_has_text || arg1 == &g_sel_insert_text ||
                arg1 == &g_sel_delete_backward || arg1 == &g_sel_set_marked ||
                arg1 == &g_sel_unmark || arg1 == &g_sel_resign ||
                arg1 == &g_sel_become || arg1 == &g_sel_is_kind_of_class ||
                arg1 == &g_sel_secure || arg1 == &g_sel_keyboard_type ||
                arg1 == &g_sel_return_key) {
                return (void *)(uintptr_t)1;
            }
            if (arg1 == &g_sel_marked_text_range && f->supports_marked_range) {
                return (void *)(uintptr_t)1;
            }
            if ((arg1 == &g_sel_delegate || arg1 == &g_sel_send_actions) && f->is_textfield) {
                return (void *)(uintptr_t)1;
            }
        }
        if (o->kind == KIND_DELEGATE) {
            if (arg1 == &g_sel_text_field_should_return) {
                return (void *)(uintptr_t)1;
            }
        }
        return NULL;
    }
    if (o && o->kind == KIND_DELEGATE) {
        mock_delegate_t *d = (mock_delegate_t *)obj;
        if (sel == &g_sel_text_field_should_return) {
            d->should_return_calls++;
            d->last_field = arg1;
            return d->should_return_ret ? (void *)(uintptr_t)1 : NULL;
        }
        return NULL;
    }
    if (o && o->kind == KIND_CLASS) {
        mock_class_t *c = (mock_class_t *)obj;
        if (strcmp(c->name, "NSString") == 0 && sel == &g_sel_string_utf8) {
            if (g_pool_depth <= 0) g_allocs_outside_pool++;
            if (g_fail_nsstring) return NULL;
            mock_nsstring_t *s = &g_ns_pool[g_ns_next++ % 8];
            const char *t = (const char *)arg1;
            size_t n = t ? strlen(t) : 0;
            if (n >= sizeof(s->buf)) n = sizeof(s->buf) - 1;
            memcpy(s->buf, t, n);
            s->buf[n] = '\0';
            s->len = n;
            s->kind = KIND_NSSTRING;
            return s;
        }
        return NULL;
    }
    if (o && o->kind == KIND_TEXT_INPUT) {
        mock_text_input_t *f = (mock_text_input_t *)obj;
        if (sel == &g_sel_has_text) {
            return (f->committed_len > 0 || f->marked_len > 0) ? (void *)(uintptr_t)1 : NULL;
        }
        if (sel == &g_sel_insert_text) {
            mock_nsstring_t *s = (mock_nsstring_t *)arg1;
            f->insert_calls++;
            /* UITextInput: insertText: replaces any active marked range. */
            f->has_marked = 0;
            f->marked_len = 0;
            f->marked_u16 = 0;
            f->marked_sel_loc = 0;
            f->marked_sel_len = 0;
            f->marked[0] = '\0';
            if (s && f->committed_len + s->len < sizeof(f->committed)) {
                memcpy(f->committed + f->committed_len, s->buf, s->len);
                f->committed_len += s->len;
                f->committed[f->committed_len] = '\0';
                f->committed_u16 += ref_utf16_len(s->buf, s->len);
            }
            return NULL;
        }
        if (sel == &g_sel_set_marked) {
            mock_nsstring_t *s = (mock_nsstring_t *)arg1;
            size_t loc = (size_t)(uintptr_t)arg2;
            size_t len = (size_t)(uintptr_t)arg3;
            f->set_marked_calls++;
            if (!s || s->len == 0) {
                f->set_marked_nil_calls++;
                f->has_marked = 0;
                f->marked_len = 0;
                f->marked_u16 = 0;
                f->marked_sel_loc = 0;
                f->marked_sel_len = 0;
                f->marked[0] = '\0';
                return NULL;
            }
            f->has_marked = 1;
            f->marked_sel_loc = loc;
            f->marked_sel_len = len;
            if (s->len < sizeof(f->marked)) {
                memcpy(f->marked, s->buf, s->len);
                f->marked_len = s->len;
                f->marked[f->marked_len] = '\0';
                f->marked_u16 = ref_utf16_len(s->buf, s->len);
            }
            return NULL;
        }
        if (sel == &g_sel_unmark) {
            f->unmark_calls++;
            if (f->has_marked && f->marked_len > 0 &&
                f->committed_len + f->marked_len < sizeof(f->committed)) {
                memcpy(f->committed + f->committed_len, f->marked, f->marked_len);
                f->committed_len += f->marked_len;
                f->committed[f->committed_len] = '\0';
                f->committed_u16 += f->marked_u16;
            }
            f->has_marked = 0;
            f->marked_len = 0;
            f->marked_u16 = 0;
            f->marked_sel_loc = 0;
            f->marked_sel_len = 0;
            f->marked[0] = '\0';
            return NULL;
        }
        if (sel == &g_sel_delete_backward) {
            f->delete_calls++;
            if (f->has_marked && f->marked_len > 0) {
                pop_last_scalar(f->marked, &f->marked_len, &f->marked_u16);
                f->marked_sel_loc = f->marked_u16;
                if (f->marked_len == 0) f->has_marked = 0;
            } else {
                pop_last_scalar(f->committed, &f->committed_len, &f->committed_u16);
            }
            return NULL;
        }
        if (sel == &g_sel_resign) {
            f->is_first_responder = 0;
            return (void *)(uintptr_t)1;
        }
        if (sel == &g_sel_become) {
            f->is_first_responder = 1;
            return (void *)(uintptr_t)1;
        }
        if (sel == &g_sel_is_kind_of_class) {
            return (arg1 == &g_cls_textfield && f->is_textfield) ? (void *)(uintptr_t)1 : NULL;
        }
        if (sel == &g_sel_marked_text_range) {
            return f->has_marked ? (void *)(uintptr_t)0x9999 : NULL;
        }
        if (sel == &g_sel_delegate) {
            return f->delegate;
        }
        if (sel == &g_sel_send_actions) {
            f->control_action_calls++;
            f->last_control_events = (uint64_t)(uintptr_t)arg1;
            return NULL;
        }
        if (sel == &g_sel_secure) return f->secure ? (void *)(uintptr_t)1 : NULL;
        if (sel == &g_sel_keyboard_type) return (void *)(uintptr_t)f->keyboard_type;
        if (sel == &g_sel_return_key) return (void *)(uintptr_t)f->return_key_type;
    }
    return NULL;
}

static void *mock_dlsym(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "objc_getClass") == 0) return (void *)mock_objc_getClass;
    if (strcmp(name, "sel_registerName") == 0) return (void *)mock_sel_registerName;
    if (strcmp(name, "objc_msgSend") == 0) return (void *)mock_objc_msgSend;
    if (strcmp(name, "objc_autoreleasePoolPush") == 0) return (void *)mock_pool_push;
    if (strcmp(name, "objc_autoreleasePoolPop") == 0) return (void *)mock_pool_pop;
    return NULL;
}

static const char *mock_getenv(const char *name) {
    if (strcmp(name, "IOSWINE_KEYBOARD") == 0) return "1";
    return NULL;
}

static int mock_send_keyboard(uint32_t show, uint32_t traits, float frame_h_pts) {
    (void)frame_h_pts;
    g_kb_last_show = show;
    g_kb_last_traits = traits;
    g_kb_req_count++;
    return 0;
}

static const keyboard_test_ops_t g_ops = {
    .dlsym_default = mock_dlsym,
    .getenv_fn = mock_getenv,
    .log_fn = NULL,
    .send_keyboard_fn = mock_send_keyboard,
};

static void reset_env(void) {
    memset(&g_field_a, 0, sizeof(g_field_a));
    memset(&g_field_b, 0, sizeof(g_field_b));
    memset(&g_delegate, 0, sizeof(g_delegate));
    g_field_a.kind = KIND_TEXT_INPUT;
    g_field_b.kind = KIND_TEXT_INPUT;
    g_delegate.kind = KIND_DELEGATE;
    g_delegate.should_return_ret = 1;
    g_ns_next = 0;
    g_fail_nsstring = 0;
    g_pool_depth = 0;
    g_pool_pushes = 0;
    g_pool_pops = 0;
    g_allocs_outside_pool = 0;
    g_kb_last_show = 99;
    g_kb_last_traits = 0;
    g_kb_req_count = 0;
    keyboard_test_reset();
    keyboard_test_configure(&g_ops);
    keyboard_init();
    keyboard_note_first_responder(&g_field_a);
}

/* Round-trip a TEXT message through the wire protocol + keyboard_handle_event. */
static void send_wire_text(uint32_t kind, const char *utf8, uint32_t count) {
    uint8_t wire[ISWS_TEXT_PAYLOAD_MIN + 256];
    isws_text_t msg = { 0 }, dec = { 0 };
    present_event_t ev = { 0 };
    msg.kind = kind;
    if (kind == ISWS_TEXT_COMMIT || kind == ISWS_TEXT_MARKED) {
        size_t len = strlen(utf8);
        msg.utf8 = (const uint8_t *)utf8;
        msg.utf8_len = len;
        msg.count = (uint32_t)len;
    } else {
        msg.count = count;
    }
    size_t n = isws_encode_text(wire, sizeof(wire), &msg);
    CHECK(n >= ISWS_TEXT_PAYLOAD_MIN);
    CHECK(isws_decode_text(wire, n, &dec) == 0);
    ev.kind = PRESENT_EV_TEXT;
    ev.u.text = dec;
    CHECK(keyboard_handle_event(&ev) == 0);
}

static void send_key_down(uint32_t keycode) {
    present_event_t ev = { 0 };
    ev.kind = PRESENT_EV_KEY;
    ev.u.key.keycode = keycode;
    ev.u.key.action = ISWS_KEY_ACTION_DOWN;
    CHECK(keyboard_handle_event(&ev) == 0);
}

/* ------------------------------------------------------------------ */
/* Test 1: UTF-8 scalar & UTF-16 code-unit matrix across scripts      */
/* ------------------------------------------------------------------ */

static void test_utf16_matrix(void) {
    static const struct {
        const char *text;
        int scalars;
        int utf16;
    } cases[] = {
        /* Hungarian (2-byte Latin-1 & Latin Extended-A) */
        { "\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91", 9, 9 }, /* árvíztűrő */
        { "\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91 t\xc3\xbck\xc3\xb6rf\xc3\xbar\xc3\xb3g\xc3\xa9p", 22, 22 },
        { "\xc3\x81RV\xc3\x8dZT\xc5\xb0R\xc5\x90", 9, 9 }, /* ÁRVÍZTŰRŐ */
        /* Japanese hiragana, katakana, BMP kanji, Ext-B supplementary kanji */
        { "\xe3\x81\xab\xe3\x81\xbb\xe3\x82\x93\xe3\x81\x94", 4, 4 }, /* にほんご */
        { "\xe3\x82\xab\xe3\x82\xbf\xe3\x82\xab\xe3\x83\x8a", 4, 4 }, /* カタカナ */
        { "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e", 3, 3 },             /* 日本語 */
        { "\xf0\xa0\xae\xb7\xe9\x87\x8e\xe5\xae\xb6", 3, 4 },         /* 𠮷野家 (U+20BB7 = 2 UTF-16) */
        /* Surrogate-pair emoji, flags, ZWJ sequences, skin tone, variation selector */
        { "\xf0\x9f\x98\x80", 1, 2 },                                 /* 😀 */
        { "\xf0\x9f\x98\x80\xf0\x9f\x98\x80", 2, 4 },                 /* 😀😀 */
        { "\xf0\x9f\x87\xad\xf0\x9f\x87\xba", 2, 4 },                 /* 🇭🇺 */
        { "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7", 5, 8 }, /* 👨‍👩‍👧 */
        { "\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd", 2, 4 },                 /* 👍🏽 */
        { "\xe2\x9d\xa4\xef\xb8\x8f", 2, 2 },                         /* ❤️ */
        /* Combining marks (NFD vs NFC & stacked diacritics) */
        { "e\xcc\x81", 2, 2 },                                        /* e + U+0301 */
        { "\xc3\xa9", 1, 1 },                                         /* é (NFC) */
        { "a\xcc\x80\xcc\xa3", 3, 3 },                                /* a + grave + dot below */
        { "e\xcc\x81\xf0\x9f\x98\x80", 3, 4 },                        /* e + acute + 😀 */
        /* RTL Arabic (plain + harakat) & Hebrew (plain + niqqud) & mixed bidi */
        { "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7", 5, 5 },         /* مرحبا */
        { "\xd9\x85\xd9\x8e\xd8\xb1\xd9\x92\xd8\xad\xd9\x8e\xd8\xa8\xd9\x8b\xd8\xa7", 9, 9 }, /* مَرْحَبًا */
        { "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d", 4, 4 },                 /* שלום */
        { "\xd7\xa9\xd6\xb8\xd7\x81\xd7\x9c\xd7\x95\xd6\xb9\xd7\x9d", 7, 7 }, /* שָׁלוֹם */
        { "Hello \xe2\x80\x8f\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7 \xf0\x9f\x98\x80", 19, 20 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t len = strlen(cases[i].text);
        CHECK(keyboard_validate_utf8(cases[i].text, len) == cases[i].scalars);
        CHECK(keyboard_utf16_length(cases[i].text, len) == cases[i].utf16);
        /* Truncating any multi-byte tail must fail both validator and UTF-16 counter. */
        if ((unsigned char)cases[i].text[len - 1] >= 0x80) {
            CHECK(keyboard_validate_utf8(cases[i].text, len - 1) == -1);
            CHECK(keyboard_utf16_length(cases[i].text, len - 1) == -1);
        }
    }

    /* Invalid sequences */
    CHECK(keyboard_utf16_length("", 0) == -1);
    CHECK(keyboard_utf16_length(NULL, 1) == -1);
    CHECK(keyboard_utf16_length("\xed\xa0\x80", 3) == -1); /* U+D800 surrogate */
    CHECK(keyboard_utf16_length("\xed\xbf\xbf", 3) == -1); /* U+DFFF surrogate */
    CHECK(keyboard_utf16_length("\xf0\x82\x82\xac", 4) == -1); /* overlong 4-byte euro */
    CHECK(keyboard_utf16_length("\xf4\x90\x80\x80", 4) == -1); /* U+110000 */
    CHECK(keyboard_utf16_length("a\x00""b", 3) == -1);
}

/* ------------------------------------------------------------------ */
/* Test 2: Hungarian text input, marked text, and backspace           */
/* ------------------------------------------------------------------ */

static void test_hungarian(void) {
    const char *hu = "\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91"; /* árvíztűrő */
    const char *hu_rest = " t\xc3\xbck\xc3\xb6rf\xc3\xbar\xc3\xb3g\xc3\xa9p";
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, hu, 0);
    CHECK(keyboard_test_marked_active() == 1);
    CHECK(g_field_a.marked_sel_loc == 9 && g_field_a.marked_sel_len == 0);
    CHECK(field_cursor_u16(&g_field_a) == 9);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(strcmp(g_field_a.committed, hu) == 0);
    CHECK(field_cursor_u16(&g_field_a) == 9);

    send_wire_text(ISWS_TEXT_COMMIT, hu_rest, 0);
    CHECK(field_cursor_u16(&g_field_a) == 22);

    /* Delete 3 scalars: 'p', 'é', 'g' */
    send_wire_text(ISWS_TEXT_DELETE, NULL, 3);
    CHECK(field_cursor_u16(&g_field_a) == 19);
    CHECK(strcmp(g_field_a.committed,
                 "\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91 t\xc3\xbck\xc3\xb6rf\xc3\xbar\xc3\xb3") == 0);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes > 0 && g_pool_pushes == g_pool_pops);
}

/* ------------------------------------------------------------------ */
/* Test 3: Japanese kana/kanji composition — commit AND cancel        */
/* ------------------------------------------------------------------ */

static void test_japanese_composition(void) {
    const char *ni = "\xe3\x81\xab";                         /* に */
    const char *niho = "\xe3\x81\xab\xe3\x81\xbb";           /* にほ */
    const char *nihongo = "\xe3\x81\xab\xe3\x81\xbb\xe3\x82\x93\xe3\x81\x94"; /* にほんご */
    const char *kanji = "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"; /* 日本語 */
    const char *kanji2 = "\xe6\xbc\xa2\xe5\xad\x97";         /* 漢字 */
    const char *yoshi = "\xf0\xa0\xae\xb7\xe9\x87\x8e\xe5\xae\xb6"; /* 𠮷野家 */
    const char *kana = "\xe3\x81\x8b\xe3\x81\xaa";           /* かな */

    /* 3a. Multi-step kana -> kanji commit via insertText: replacing marked range */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, ni, 0);
    CHECK(g_field_a.marked_sel_loc == 1 && keyboard_test_marked_active() == 1);
    send_wire_text(ISWS_TEXT_MARKED, niho, 0);
    CHECK(g_field_a.marked_sel_loc == 2);
    send_wire_text(ISWS_TEXT_MARKED, nihongo, 0);
    CHECK(g_field_a.marked_sel_loc == 4);
    send_wire_text(ISWS_TEXT_COMMIT, kanji, 0);
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(strcmp(g_field_a.committed, kanji) == 0);
    CHECK(g_field_a.marked_len == 0);
    CHECK(field_cursor_u16(&g_field_a) == 3);

    /* 3b. Marked -> unmarkText commits in place after existing text */
    send_wire_text(ISWS_TEXT_MARKED, kanji2, 0);
    CHECK(g_field_a.marked_sel_loc == 2 && field_cursor_u16(&g_field_a) == 5);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(strcmp(g_field_a.committed, "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe6\xbc\xa2\xe5\xad\x97") == 0);
    CHECK(field_cursor_u16(&g_field_a) == 5);

    /* 3c. Cancel active composition via ESC key: leaves committed text intact,
     * sends setMarkedText:nil selectedRange:{0,0}, does NOT hide keyboard. */
    int kb_reqs_before = g_kb_req_count;
    send_wire_text(ISWS_TEXT_MARKED, kana, 0);
    CHECK(keyboard_test_marked_active() == 1);
    CHECK(g_field_a.has_marked == 1 && field_cursor_u16(&g_field_a) == 7);
    send_key_down(ISWS_KEY_ESC);
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(g_field_a.has_marked == 0 && g_field_a.marked_len == 0);
    CHECK(g_field_a.set_marked_nil_calls == 1);
    CHECK(strcmp(g_field_a.committed, "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe6\xbc\xa2\xe5\xad\x97") == 0);
    CHECK(field_cursor_u16(&g_field_a) == 5);
    CHECK(g_kb_req_count == kb_reqs_before); /* keyboard stayed visible */

    /* Second ESC when not composing hides the visible keyboard. */
    send_key_down(ISWS_KEY_ESC);
    CHECK(g_kb_req_count == kb_reqs_before + 1 && g_kb_last_show == 0);

    /* 3d. Supplementary-plane kanji (Extension B surrogate pair) UTF-16 offset */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, yoshi, 0);
    CHECK(g_field_a.marked_sel_loc == 4 && g_field_a.marked_sel_len == 0);
    CHECK(keyboard_cancel_marked_text() == 0);
    CHECK(keyboard_test_marked_active() == 0 && g_field_a.committed_len == 0);
    CHECK(keyboard_cancel_marked_text() == 0); /* idempotent no-op */
    CHECK(g_field_a.set_marked_nil_calls == 1);

    /* 3e. Backspace through all marked kana on an empty field clears marked state */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, kana, 0);
    CHECK(keyboard_test_marked_active() == 1);
    send_wire_text(ISWS_TEXT_DELETE, NULL, 2);
    CHECK(g_field_a.committed_len == 0 && g_field_a.marked_len == 0);
    CHECK(keyboard_test_marked_active() == 0);
    int unmark_before = g_field_a.unmark_calls;
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(g_field_a.unmark_calls == unmark_before); /* no spurious unmark */

    /* 3f. Switching first responder while composing clears marked state */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, ni, 0);
    CHECK(keyboard_test_marked_active() == 1);
    keyboard_note_first_responder(&g_field_b);
    CHECK(keyboard_test_marked_active() == 0);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(g_field_b.unmark_calls == 0);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes > 0 && g_pool_pushes == g_pool_pops);
}

/* ------------------------------------------------------------------ */
/* Test 4: Emoji surrogate pairs & combining marks (080 live flow)    */
/* ------------------------------------------------------------------ */

static void test_emoji_and_combining_marks(void) {
    const char *grin = "\xf0\x9f\x98\x80"; /* 😀 */
    const char *e_acute_grin = "e\xcc\x81\xf0\x9f\x98\x80"; /* e + U+0301 + 😀 */
    const char *family = "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7";
    const char *stacked = "a\xcc\x80\xcc\xa3";

    /* Exact replay of the live PC 080-edit-utf16 UIKit flow:
     * 😀 marked -> start=2, replaced by e+acute+😀 -> start=4,
     * unmark -> 4, second 😀 marked -> start=6, '!' commit -> start=5 (e+acute+😀!). */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, grin, 0);
    CHECK(g_field_a.marked_sel_loc == 2 && field_cursor_u16(&g_field_a) == 2);
    send_wire_text(ISWS_TEXT_MARKED, e_acute_grin, 0);
    CHECK(g_field_a.marked_sel_loc == 4 && field_cursor_u16(&g_field_a) == 4);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(field_cursor_u16(&g_field_a) == 4);
    send_wire_text(ISWS_TEXT_MARKED, grin, 0);
    CHECK(g_field_a.marked_sel_loc == 2 && field_cursor_u16(&g_field_a) == 6);
    send_wire_text(ISWS_TEXT_COMMIT, "!", 0);
    CHECK(field_cursor_u16(&g_field_a) == 5);
    CHECK(strcmp(g_field_a.committed, "e\xcc\x81\xf0\x9f\x98\x80!") == 0);

    /* ZWJ family emoji (5 scalars, 8 UTF-16) and stacked combining marks (3 UTF-16) */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, family, 0);
    CHECK(g_field_a.marked_sel_loc == 8 && field_cursor_u16(&g_field_a) == 8);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    send_wire_text(ISWS_TEXT_MARKED, stacked, 0);
    CHECK(g_field_a.marked_sel_loc == 3 && field_cursor_u16(&g_field_a) == 11);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(field_cursor_u16(&g_field_a) == 11);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes > 0 && g_pool_pushes == g_pool_pops);
}

/* ------------------------------------------------------------------ */
/* Test 5: RTL Arabic & Hebrew (plain, diacritics, mixed bidi)        */
/* ------------------------------------------------------------------ */

static void test_rtl_arabic_hebrew(void) {
    const char *ar = "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7"; /* مرحبا (5) */
    const char *ar_vow = "\xd9\x85\xd9\x8e\xd8\xb1\xd9\x92\xd8\xad\xd9\x8e\xd8\xa8\xd9\x8b\xd8\xa7"; /* مَرْحَبًا (9) */
    const char *ar_cancel = "\xd8\xaa\xd8\xac\xd8\xb1\xd8\xa8\xd8\xa9"; /* تجربة (5) */
    const char *he = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d"; /* שלום (4) */
    const char *he_vow = "\xd7\xa9\xd6\xb8\xd7\x81\xd7\x9c\xd7\x95\xd6\xb9\xd7\x9d"; /* שָׁלוֹם (7) */
    const char *bidi = "Hello \xe2\x80\x8f\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7 \xf0\x9f\x98\x80";

    /* Arabic marked -> vocalized commit -> cancel second composition */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, ar, 0);
    CHECK(g_field_a.marked_sel_loc == 5 && field_cursor_u16(&g_field_a) == 5);
    send_wire_text(ISWS_TEXT_MARKED, ar_vow, 0);
    CHECK(g_field_a.marked_sel_loc == 9 && field_cursor_u16(&g_field_a) == 9);
    send_wire_text(ISWS_TEXT_COMMIT, ar_vow, 0);
    CHECK(strcmp(g_field_a.committed, ar_vow) == 0 && field_cursor_u16(&g_field_a) == 9);
    send_wire_text(ISWS_TEXT_MARKED, ar_cancel, 0);
    CHECK(g_field_a.marked_sel_loc == 5 && field_cursor_u16(&g_field_a) == 14);
    send_key_down(ISWS_KEY_ESC);
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(strcmp(g_field_a.committed, ar_vow) == 0 && field_cursor_u16(&g_field_a) == 9);

    /* Hebrew marked + unmark + vocalized + deleteBackward */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, he, 0);
    CHECK(g_field_a.marked_sel_loc == 4);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    send_wire_text(ISWS_TEXT_COMMIT, " ", 0);
    send_wire_text(ISWS_TEXT_MARKED, he_vow, 0);
    CHECK(g_field_a.marked_sel_loc == 7 && field_cursor_u16(&g_field_a) == 12);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(field_cursor_u16(&g_field_a) == 12);
    send_wire_text(ISWS_TEXT_DELETE, NULL, 1);
    CHECK(field_cursor_u16(&g_field_a) == 11);

    /* Mixed LTR + RLM + Hebrew + Arabic + Emoji */
    reset_env();
    send_wire_text(ISWS_TEXT_MARKED, bidi, 0);
    CHECK(g_field_a.marked_sel_loc == 20 && field_cursor_u16(&g_field_a) == 20);
    send_wire_text(ISWS_TEXT_UNMARK, NULL, 0);
    CHECK(strcmp(g_field_a.committed, bidi) == 0);
    CHECK(field_cursor_u16(&g_field_a) == 20);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes > 0 && g_pool_pushes == g_pool_pops);
}

/* ------------------------------------------------------------------ */
/* Test 6: Scalar-cap, max 4-byte UTF-8 buffer, and pool balance      */
/* ------------------------------------------------------------------ */

static void test_limits_and_pool(void) {
    /* 6a. ASCII scalar cap (4096 allowed, 4097 rejected) */
    char ascii[4098];
    memset(ascii, 'a', sizeof(ascii));
    CHECK(keyboard_validate_utf8(ascii, 4096) == 4096);
    CHECK(keyboard_utf16_length(ascii, 4096) == 4096);
    CHECK(keyboard_validate_utf8(ascii, 4097) == -1);
    CHECK(keyboard_utf16_length(ascii, 4097) == -1);

    /* 6b. Max 4096 4-byte emoji = 16384 UTF-8 bytes = 8192 UTF-16 units */
    char emojis[4097 * 4];
    for (int i = 0; i < 4097; i++) {
        emojis[i * 4 + 0] = (char)0xf0;
        emojis[i * 4 + 1] = (char)0x9f;
        emojis[i * 4 + 2] = (char)0x98;
        emojis[i * 4 + 3] = (char)0x80;
    }
    CHECK(keyboard_validate_utf8(emojis, 4096 * 4) == 4096);
    CHECK(keyboard_utf16_length(emojis, 4096 * 4) == 8192);
    CHECK(keyboard_validate_utf8(emojis, 4097 * 4) == -1);
    CHECK(keyboard_utf16_length(emojis, 4097 * 4) == -1);

    reset_env();
    CHECK(keyboard_set_marked_text(emojis, 4096 * 4) == 4096);
    CHECK(g_field_a.marked_sel_loc == 8192 && g_field_a.marked_len == 16384);
    CHECK(keyboard_commit_text(emojis, 4096 * 4) == 4096);
    CHECK(g_field_a.committed_len == 16384 && g_field_a.committed_u16 == 8192);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);

    /* 6c. Pool balanced even when NSString creation fails */
    g_fail_nsstring = 1;
    CHECK(keyboard_commit_text("x", 1) == -1);
    CHECK(keyboard_set_marked_text("x", 1) == -1);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    g_fail_nsstring = 0;
}

/* ------------------------------------------------------------------ */
/* Test 7: Full Hungarian accents, UITextField Return/Search/Send,    */
/*         markedTextRange clear on backspace, and field trait swap   */
/* ------------------------------------------------------------------ */

static void test_return_and_hu_086(void) {
    /* 7a. Full Hungarian accented alphabet (lower + upper) */
    const char *hu_all =
        "\xc3\xa1\xc3\xa9\xc3\xad\xc3\xb3\xc3\xb6\xc5\x91\xc3\xba\xc3\xbc\xc5\xb1"
        "\xc3\x81\xc3\x89\xc3\x8d\xc3\x93\xc3\x96\xc5\x90\xc3\x9a\xc3\x9c\xc5\xb0";
    reset_env();
    g_field_a.supports_marked_range = 1;
    CHECK(keyboard_validate_utf8(hu_all, strlen(hu_all)) == 18);
    CHECK(keyboard_utf16_length(hu_all, strlen(hu_all)) == 18);
    send_wire_text(ISWS_TEXT_COMMIT, "Szia ", 0);
    send_wire_text(ISWS_TEXT_MARKED, hu_all, 0);
    CHECK(keyboard_test_marked_active() == 1);
    CHECK(g_field_a.marked_sel_loc == 18 && field_cursor_u16(&g_field_a) == 23);
    /* Backspace all 18 marked Hungarian accents while "Szia " remains committed:
     * markedTextRange becomes nil, so g_marked_active must clear even though hasText == 1! */
    send_wire_text(ISWS_TEXT_DELETE, NULL, 18);
    CHECK(g_field_a.marked_len == 0 && strcmp(g_field_a.committed, "Szia ") == 0);
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(g_pool_depth == 0 && g_pool_pushes == g_pool_pops);

    /* 7b. UITextField / UISearchTextField / SwiftUI TextField Return key */
    reset_env();
    g_field_a.is_textfield = 1;
    g_field_a.delegate = &g_delegate;
    g_delegate.should_return_ret = 1;
    send_wire_text(ISWS_TEXT_MARKED, "\xc3\xa1rv\xc3\xadz", 0); /* árvíz */
    CHECK(keyboard_test_marked_active() == 1);
    send_key_down(ISWS_KEY_ENTER);
    /* Active marked text was unmarked first, delegate called, EditingDidEndOnExit fired,
     * and NO raw "\n" was appended to the single-line UITextField! */
    CHECK(keyboard_test_marked_active() == 0);
    CHECK(strcmp(g_field_a.committed, "\xc3\xa1rv\xc3\xadz") == 0);
    CHECK(g_delegate.should_return_calls == 1 && g_delegate.last_field == &g_field_a);
    CHECK(g_field_a.control_action_calls == 1 && g_field_a.last_control_events == 0x80000ULL);

    /* Soft-IME commitText("\n") and AKEYCODE_SEARCH (84) / NUMPAD_ENTER (160) also submit! */
    send_wire_text(ISWS_TEXT_COMMIT, "\n", 0);
    CHECK(g_delegate.should_return_calls == 2 && g_field_a.control_action_calls == 2);
    CHECK(strcmp(g_field_a.committed, "\xc3\xa1rv\xc3\xadz") == 0);
    send_key_down(84u);  /* AKEYCODE_SEARCH */
    CHECK(g_delegate.should_return_calls == 3 && g_field_a.control_action_calls == 3);
    send_key_down(160u); /* AKEYCODE_NUMPAD_ENTER */
    CHECK(g_delegate.should_return_calls == 4 && g_field_a.control_action_calls == 4);

    /* Delegate veto (textFieldShouldReturn: -> NO) suppresses EditingDidEndOnExit */
    g_delegate.should_return_ret = 0;
    send_key_down(ISWS_KEY_ENTER);
    CHECK(g_delegate.should_return_calls == 5);
    CHECK(g_field_a.control_action_calls == 4);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes > 0 && g_pool_pushes == g_pool_pops);

    /* 7c. UITextView (is_textfield == 0) still inserts "\n" on Return */
    reset_env();
    g_field_a.is_textfield = 0;
    send_wire_text(ISWS_TEXT_COMMIT, "line1", 0);
    send_key_down(ISWS_KEY_ENTER);
    send_wire_text(ISWS_TEXT_COMMIT, "line2", 0);
    CHECK(strcmp(g_field_a.committed, "line1\nline2") == 0);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes > 0 && g_pool_pushes == g_pool_pops);

    /* 7d. Direct focus switch from email field -> secure password field refreshes traits */
    reset_env();
    g_field_a.keyboard_type = 4;   /* email */
    g_field_a.return_key_type = 1; /* go */
    g_field_b.secure = 1;
    g_field_b.keyboard_type = 0;
    g_field_b.return_key_type = 4; /* done */
    int reqs_before = g_kb_req_count;
    keyboard_note_first_responder(&g_field_b);
    CHECK(g_kb_req_count == reqs_before + 1);
    CHECK(g_kb_last_show == 1);
    CHECK((g_kb_last_traits & KB_TRAIT_SECURE) != 0);
    CHECK(((g_kb_last_traits >> KB_TRAIT_RETURN_SHIFT) & 0xFu) == 4u);
    CHECK(g_pool_depth == 0 && g_allocs_outside_pool == 0);
    CHECK(g_pool_pushes == g_pool_pops);
}

int main(void) {
    test_utf16_matrix();
    test_hungarian();
    test_japanese_composition();
    test_emoji_and_combining_marks();
    test_rtl_arabic_hebrew();
    test_limits_and_pool();
    test_return_and_hu_086();
    printf("keyboard_i18n_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
