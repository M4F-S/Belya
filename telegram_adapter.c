#include "common.h"
#include "telegram_adapter.h"
#include "belya_channel.h"
#include "telegram_render.h"
#include "chat_bridge_adapter.h"
#include "build_info.h"
#include <curl/curl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_telegram_interrupted = false;

static void telegram_sig_handler(int sig) {
    (void)sig;
    g_telegram_interrupted = true;
}

static size_t tg_curl_sink_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    DynString *ds = (DynString *)userdata;
    dyn_str_append_len(ds, (const char *)ptr, total);
    return total;
}

static JsonValue *telegram_http_post(TelegramBot *bot, const char *method, const JsonValue *payload) {
    if (!bot || !bot->bot_token || !method) return NULL;

    CURL *curl = curl_easy_init();
    if (!curl) return NULL;

    char url[512];
    /* TELEGRAM_API_BASE lets tests point the adapter at a local fake server. */
    const char *api_base = getenv("TELEGRAM_API_BASE");
    if (api_base && api_base[0]) {
        snprintf(url, sizeof(url), "%s/bot%s/%s", api_base, bot->bot_token, method);
    } else {
        snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/%s", bot->bot_token, method);
    }

    char *json_body = payload ? json_serialize(payload) : xstrdup("{}");

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");

    DynString response_body = dyn_str_new();

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, tg_curl_sink_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);

    CURLcode code = curl_easy_perform(curl);

    free(json_body);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (code != CURLE_OK) {
        dyn_str_free(&response_body);
        return NULL;
    }

    JsonValue *root = json_parse(response_body.data);
    dyn_str_free(&response_body);
    return root;
}

static bool telegram_is_authorized(TelegramBot *bot, const char *chat_id) {
    if (!bot->allowed_chat_id || strlen(bot->allowed_chat_id) == 0) {
        // Zero-trust: Refuse all if allowed_chat_id is not explicitly configured
        return false;
    }
    if (!chat_id) return false;

    // Check exact match or comma-separated list
    char *list_copy = xstrdup(bot->allowed_chat_id);
    if (!list_copy) return false;
    char *token = strtok(list_copy, ", ");
    bool authorized = false;

    while (token) {
        if (strcmp(token, chat_id) == 0) {
            authorized = true;
            break;
        }
        token = strtok(NULL, ", ");
    }
    free(list_copy);
    return authorized;
}

TelegramBot *telegram_bot_init(const char *bot_token, const char *allowed_chat_id) {
    if (!bot_token || strlen(bot_token) == 0) return NULL;

    TelegramBot *bot = calloc(1, sizeof(TelegramBot));
    if (!bot) return NULL;
    bot->bot_token = xstrdup(bot_token);
    bot->allowed_chat_id = xstrdup(allowed_chat_id ? allowed_chat_id : "");
    if (!bot->bot_token || !bot->allowed_chat_id) {
        free(bot->bot_token);
        free(bot->allowed_chat_id);
        free(bot);
        return NULL;
    }
    bot->last_update_id = 0;
    bot->running = false;
    return bot;
}

bool telegram_bot_send_message(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text || strlen(text) == 0) return false;

    /* Several callers hand us strings that already contain Telegram HTML while
       sending with no parse_mode, so users were shown the raw tags. Decide here,
       at the single choke point, and fall back to plain text if Telegram rejects
       the markup (unbalanced tags, unsupported nesting) rather than lose it. */
    bool html_like = strstr(text, "<b>") || strstr(text, "</b>") ||
                     strstr(text, "<code>") || strstr(text, "<pre>") ||
                     strstr(text, "<i>") || strstr(text, "<tg-spoiler>");

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "text", json_create_string(text));
    if (html_like) json_obj_add(payload, "parse_mode", json_create_string("HTML"));

    JsonValue *resp = telegram_http_post(bot, "sendMessage", payload);
    json_free(payload);

    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    if (ok || !html_like) return ok;

    JsonValue *plain = json_create_object();
    json_obj_add(plain, "chat_id", json_create_string(chat_id));
    json_obj_add(plain, "text", json_create_string(text));
    JsonValue *r2 = telegram_http_post(bot, "sendMessage", plain);
    json_free(plain);
    if (!r2) return false;
    bool ok2 = json_obj_get_bool(r2, "ok", false);
    json_free(r2);
    return ok2;
}

double telegram_bot_send_status_message(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text || strlen(text) == 0) return 0;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "text", json_create_string(text));

    JsonValue *resp = telegram_http_post(bot, "sendMessage", payload);
    json_free(payload);

    if (!resp) return 0;
    double msg_id = 0;
    JsonValue *res_obj = json_obj_get(resp, "result");
    if (res_obj) {
        msg_id = json_obj_get_num(res_obj, "message_id", 0);
    }
    json_free(resp);
    return msg_id;
}

bool telegram_bot_edit_message(TelegramBot *bot, const char *chat_id, double message_id, const char *text) {
    if (!bot || !chat_id || message_id <= 0 || !text || strlen(text) == 0) return false;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "message_id", json_create_number(message_id));
    json_obj_add(payload, "text", json_create_string(text));

    JsonValue *resp = telegram_http_post(bot, "editMessageText", payload);
    json_free(payload);

    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

bool telegram_bot_delete_message(TelegramBot *bot, const char *chat_id, double message_id) {
    if (!bot || !chat_id || message_id <= 0) return false;

    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "message_id", json_create_number(message_id));

    JsonValue *resp = telegram_http_post(bot, "deleteMessage", payload);
    json_free(payload);

    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

bool telegram_bot_send_chat_action(TelegramBot *bot, const char *chat_id, const char *action) {
    if (!bot || !chat_id || !action) return false;
    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "action", json_create_string(action));
    JsonValue *resp = telegram_http_post(bot, "sendChatAction", payload);
    json_free(payload);
    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

bool telegram_bot_send_chunks(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text) return false;

    size_t len = strlen(text);
    const size_t CHUNK_SIZE = 3800; // Telegram limit is 4096, stay safely below

    if (len <= CHUNK_SIZE) {
        return telegram_bot_send_message(bot, chat_id, text);
    }

    size_t offset = 0;
    while (offset < len) {
        size_t take = (len - offset > CHUNK_SIZE) ? CHUNK_SIZE : (len - offset);

        // M3: never split a UTF-8 sequence mid-codepoint.
        // If the byte right at the cut is a continuation byte (0b10xxxxxx),
        // back off until we land on a boundary (lead byte or ASCII).
        while (take > 0) {
            unsigned char b = (unsigned char)text[offset + take];
            if ((b & 0xC0) != 0x80) break; // not a continuation byte: safe boundary
            take--;
        }
        // If the whole chunk is one giant multibyte run (unlikely), fall back to min 1 byte
        if (take == 0) take = 1;

        // Prefer splitting on a newline if one exists reasonably close to the boundary
        // (keeps code blocks / lists intact and avoids Telegram "message is too long"
        // on markdown from a truncated fence). Search backwards within a bounded window.
        if (take < len - offset) {
            size_t win = take > 400 ? 400 : take;
            size_t nl = take;
            while (nl > 0 && (take - nl) < win && text[offset + nl - 1] != '\n') nl--;
            if (nl > 0 && text[offset + nl - 1] == '\n') take = nl;
        }

        char *chunk = malloc(take + 1);
        if (!chunk) return false;
        memcpy(chunk, text + offset, take);
        chunk[take] = '\0';

        if (!telegram_bot_send_message(bot, chat_id, chunk)) {
            /* A silent gap mid-answer is worse than a reported failure: the user
               reads a truncated reply and believes it is complete. */
            free(chunk);
            return false;
        }
        free(chunk);

        offset += take;
        struct timespec ts = {0, 50000000L};
        nanosleep(&ts, NULL); // 50ms delay between consecutive Telegram messages
    }
    return true;
}

/* One bounded Telegram message: head + <pre>body</pre> + tail. snprintf only —
   the security sweeper (and reviewers) treat strcpy/strcat/sprintf as CWE-120. */
static char *telegram_pre_message(const char *head, const char *body, size_t body_len, const char *tail) {
    size_t need = strlen(head) + 5 + body_len + 6 + strlen(tail) + 1;
    char *msg = malloc(need);
    if (!msg) return NULL;
    int n = snprintf(msg, need, "%s<pre>%.*s</pre>%s", head, (int)body_len, body, tail);
    if (n < 0 || (size_t)n >= need) {
        free(msg);
        return NULL;
    }
    return msg;
}

/* Bytes of `escaped` that belong to one chunk starting at `pos`: the largest
   prefix of at most `limit` bytes that ends on a newline (so an HTML entity is
   never cut), else a UTF-8-boundary-safe hard split. */
static size_t pre_chunk_len(const char *escaped, size_t len, size_t pos, size_t limit) {
    size_t avail = len - pos;
    size_t take = (avail > limit) ? limit : avail;
    while (take > 0 && escaped[pos + take - 1] != '\n') take--;
    if (take == 0) {
        take = (avail > limit) ? limit : avail;
        while (take > 0 && pos + take < len &&
               ((unsigned char)escaped[pos + take] & 0xC0) == 0x80) take--;
        if (take == 0) take = 1;
    }
    return take;
}

/* Send an HTML <pre> block whose body may exceed one Telegram message. Every
   chunk is a complete, valid message with its own <pre> wrapper; `header` rides
   the first one, `trailer` the last. Returns true only if every chunk was
   accepted. */
static bool telegram_send_pre_blocks(TelegramBot *bot, const char *chat_id,
                                     const char *header, const char *escaped,
                                     const char *trailer) {
    if (!bot || !chat_id || !escaped) return false;
    if (!header) header = "";
    if (!trailer) trailer = "";
    size_t len = strlen(escaped);
    const size_t LIMIT = 3500; /* chunk limit for the escaped body */

    size_t total_chunks = 0;
    for (size_t pos = 0; pos < len; ) {
        size_t take = pre_chunk_len(escaped, len, pos, LIMIT);
        pos += take;
        total_chunks++;
    }
    if (total_chunks == 0) return telegram_bot_send_message(bot, chat_id, header);

    size_t pos = 0;
    for (size_t idx = 1; pos < len; idx++) {
        size_t take = pre_chunk_len(escaped, len, pos, LIMIT);
        bool last = (pos + take >= len);

        char cont[160];
        const char *head = header;
        if (idx > 1) {
            snprintf(cont, sizeof(cont), "<b>… (continued %zu/%zu)</b>\n", idx, total_chunks);
            head = cont;
        }

        char *msg = telegram_pre_message(head, escaped + pos, take, last ? trailer : "");
        if (!msg) return false;
        bool ok = telegram_bot_send_message(bot, chat_id, msg);
        free(msg);
        if (!ok) return false;
        pos += take;
    }
    return true;
}

/* Per-message tool-step budget.
 *
 * The old hard-coded 10 steps could not carry a multi-phase job (self-audit,
 * migration, large refactor): the turn was force-summarised half way and the
 * work had to be resumed by hand, one user message at a time. Operators can
 * now raise it with BELYA_TELEGRAM_MAX_STEPS without a rebuild. Clamped to
 * 1..100 so a typo cannot start an unbounded turn.
 */
static int telegram_step_budget(void) {
    const char *env = getenv("BELYA_TELEGRAM_MAX_STEPS");
    int steps = (env && *env) ? atoi(env) : 10;
    if (steps < 1) steps = 1;
    if (steps > 100) steps = 100;
    return steps;
}

typedef struct {
    TelegramBot *bot;
    char chat_id[64];
    DynString buf;
    double msg_id;
    time_t last_edit;
    int edits;
    bool disabled;
} TelegramStream;

static bool tg_send_html(TelegramBot *bot, const char *chat_id, const char *html, double *out_id) {
    if (!bot || !chat_id || !html || !html[0]) return false;
    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "text", json_create_string(html));
    json_obj_add(payload, "parse_mode", json_create_string("HTML"));
    JsonValue *resp = telegram_http_post(bot, "sendMessage", payload);
    json_free(payload);
    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    if (ok && out_id) {
        JsonValue *res = json_obj_get(resp, "result");
        if (res) *out_id = json_obj_get_num(res, "message_id", 0);
    }
    json_free(resp);
    return ok;
}

static bool tg_edit_html(TelegramBot *bot, const char *chat_id, double msg_id, const char *html) {
    if (!bot || !chat_id || msg_id <= 0 || !html || !html[0]) return false;
    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(chat_id));
    json_obj_add(payload, "message_id", json_create_number(msg_id));
    json_obj_add(payload, "text", json_create_string(html));
    json_obj_add(payload, "parse_mode", json_create_string("HTML"));
    JsonValue *resp = telegram_http_post(bot, "editMessageText", payload);
    json_free(payload);
    if (!resp) return false;
    bool ok = json_obj_get_bool(resp, "ok", false);
    json_free(resp);
    return ok;
}

/*
 * Reasoning deltas are dropped: the model's private deliberation never belongs
 * in a user's chat. Content deltas accumulate and repaint a single message,
 * throttled to ~1/second because Telegram rate-limits editMessageText.
 */
/* Turbo mode: auto-approve ASK-tier calls. DENY is not affected -
 * see permission_apply_turbo(). Armed if BELYA_TURBO=1 in environment,
 * if persistent marker file exists on disk (default /opt/belya/.turbo),
 * or for a bounded window via /turbo <minutes>. */
static time_t g_turbo_until = 0;

static const char *turbo_state_path(void) {
    const char *p = getenv("BELYA_TURBO_FILE");
    return (p && *p) ? p : "/opt/belya/.turbo";
}

static int turbo_active(void) {
    /* 1. Environment variable override */
    const char *env = getenv("BELYA_TURBO");
    if (env && (env[0] == '1' || strcasecmp(env, "true") == 0 || strcasecmp(env, "on") == 0)) {
        return 1;
    }

    /* 2. Persistent marker file on disk (default /opt/belya/.turbo) */
    if (access(turbo_state_path(), F_OK) == 0) {
        return 1;
    }

    /* 3. Bounded time-window (/turbo <minutes>) */
    if (g_turbo_until > time(NULL)) {
        return 1;
    }

    return 0;
}

static void telegram_stream_cb(const char *chunk, bool is_reasoning, void *userdata) {
    TelegramStream *s = (TelegramStream *)userdata;
    if (!s || s->disabled || !chunk || !chunk[0]) return;
    if (is_reasoning) return;

    dyn_str_append(&s->buf, chunk);
    if (s->buf.len > 12000) { /* runaway guard; end-of-turn send handles the rest */
        s->disabled = true;
        return;
    }

    /* Cap on the RENDERED bytes: escaping expands '<' 4x and '&' 5x, so a
     * markdown-size check lets oversized HTML through and Telegram rejects it. */
    char *html = telegram_render_html(s->buf.data);
    if (!html) {
        s->disabled = true;
        return;
    }
    if (strlen(html) > 3500) {
        s->disabled = true;
        free(html);
        return;
    }

    time_t now = time(NULL);
    if (s->msg_id == 0) {
        double id = 0;
        if (tg_send_html(s->bot, s->chat_id, html, &id)) {
            s->msg_id = id;
            s->last_edit = now;
        } else {
            s->disabled = true;
        }
        free(html);
        return;
    }

    if (now - s->last_edit < 1) {
        free(html);
        return;
    }
    if (!tg_edit_html(s->bot, s->chat_id, s->msg_id, html)) s->disabled = true;
    free(html);
    s->last_edit = now;
    s->edits++;
}

/* Final answer as Telegram HTML, falling back to plain text if parsing fails. */
bool telegram_bot_send_rich(TelegramBot *bot, const char *chat_id, const char *text) {
    if (!bot || !chat_id || !text || !text[0]) return false;
    char *html = telegram_render_html(text);
    if (html && strlen(html) <= 3900 && tg_send_html(bot, chat_id, html, NULL)) {
        free(html);
        return true;
    }
    free(html);
    return telegram_bot_send_chunks(bot, chat_id, text);
}

typedef struct {
    TelegramBot *bot;
    char current_chat_id[64];
} TelegramPromptContext;

static void telegram_html_escape(const char *in, char *out, size_t out_sz) {
    if (!in) { if (out_sz > 0) out[0] = '\0'; return; }
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 8 < out_sz; p++) {
        switch (*p) {
            case '&': memcpy(out + o, "&amp;", 5); o += 5; break;
            case '<': memcpy(out + o, "&lt;", 4); o += 4; break;
            case '>': memcpy(out + o, "&gt;", 4); o += 4; break;
            case '"': memcpy(out + o, "&quot;", 6); o += 6; break;
            case '\'': memcpy(out + o, "&#39;", 5); o += 5; break;
            default: out[o++] = (char)*p; break;
        }
    }
    out[o] = '\0';
}

static bool telegram_permission_prompt_callback(BelyaHarness *h, const char *name, const char *args, void *userdata) {
    (void)h;
    TelegramPromptContext *ctx = (TelegramPromptContext *)userdata;
    if (!ctx || !ctx->bot || strlen(ctx->current_chat_id) == 0) return false;

    char prompt_text[4096];
    char esc_args[1024];
    telegram_html_escape(args ? args : "{}", esc_args, sizeof(esc_args));
    char esc_name[128];
    telegram_html_escape(name ? name : "unknown", esc_name, sizeof(esc_name));
    snprintf(prompt_text, sizeof(prompt_text),
        "🛡️ <b>Security Gate: Authorization Required</b>\n\n"
        "<b>Tool:</b> <code>%s</code>\n"
        "<b>Arguments:</b>\n<code>%s</code>",
        esc_name, esc_args);

    // Build Inline Keyboard
    JsonValue *payload = json_create_object();
    json_obj_add(payload, "chat_id", json_create_string(ctx->current_chat_id));
    json_obj_add(payload, "text", json_create_string(prompt_text));
    json_obj_add(payload, "parse_mode", json_create_string("HTML"));

    JsonValue *markup = json_create_object();
    JsonValue *keyboard = json_create_array();
    JsonValue *row = json_create_array();

    JsonValue *btn_app = json_create_object();
    json_obj_add(btn_app, "text", json_create_string("✅ Approve"));
    json_obj_add(btn_app, "callback_data", json_create_string("approve"));
    json_arr_add(row, btn_app);

    JsonValue *btn_deny = json_create_object();
    json_obj_add(btn_deny, "text", json_create_string("❌ Deny"));
    json_obj_add(btn_deny, "callback_data", json_create_string("deny"));
    json_arr_add(row, btn_deny);

    json_arr_add(keyboard, row);
    json_obj_add(markup, "inline_keyboard", keyboard);
    json_obj_add(payload, "reply_markup", markup);

    JsonValue *send_resp = telegram_http_post(ctx->bot, "sendMessage", payload);
    json_free(payload);

    if (!send_resp) return false;

    // Extract message_id to edit later
    JsonValue *res_obj = json_obj_get(send_resp, "result");
    double msg_id = res_obj ? json_obj_get_num(res_obj, "message_id", 0) : 0;
    json_free(send_resp);

    // Poll for callback_query response (up to 60 seconds timeout)
    int poll_attempts = 30; // 30 * 2s = 60s
    bool decision = false;
    bool answered = false;

    while (!answered && poll_attempts-- > 0 && !g_telegram_interrupted) {
        JsonValue *up_payload = json_create_object();
        json_obj_add(up_payload, "offset", json_create_number(ctx->bot->last_update_id + 1));
        json_obj_add(up_payload, "timeout", json_create_number(2));

        JsonValue *up_resp = telegram_http_post(ctx->bot, "getUpdates", up_payload);
        json_free(up_payload);

        if (up_resp) {
            JsonValue *updates = json_obj_get(up_resp, "result");
            if (updates && updates->type == JSON_ARRAY) {
                for (size_t i = 0; i < updates->u.array.count; i++) {
                    JsonValue *up = updates->u.array.items[i];
                            long u_id = (long)json_obj_get_num(up, "update_id", 0);
                            if (!json_obj_get(up, "callback_query")) {
                                /* A plain message arrived while we were waiting for a button.
                                   Leave it unacknowledged so the main loop still sees it, and
                                   abandon the prompt: acknowledging it here destroyed the
                                   user's message by advancing the offset past it. */
                                ctx->bot->last_update_id = u_id - 1;
                                answered = true;
                                decision = false;
                                break;
                            }
                            if (u_id > ctx->bot->last_update_id) ctx->bot->last_update_id = u_id;

                    JsonValue *cb = json_obj_get(up, "callback_query");
                    if (cb) {
                        const char *cb_id = json_obj_get_str(cb, "id");
                        const char *data = json_obj_get_str(cb, "data");
                        JsonValue *cb_msg = json_obj_get(cb, "message");
                        double cb_msg_id = cb_msg ? json_obj_get_num(cb_msg, "message_id", 0) : 0;

                        // M1: verify the callback sender before honoring an authorization decision.
                        // Only the bot's configured owner (allowed_chat_id) may approve/deny —
                        // in a group chat an arbitrary member must NOT be able to approve.
                        bool sender_ok = false;
                        JsonValue *cb_from = json_obj_get(cb, "from");
                        double from_id = cb_from ? json_obj_get_num(cb_from, "id", 0) : 0;
                        if (from_id > 0 && ctx->bot->allowed_chat_id && strlen(ctx->bot->allowed_chat_id) > 0) {
                            char from_str[32];
                            snprintf(from_str, sizeof(from_str), "%.0f", from_id);
                            /* allowed_chat_id may be a comma-separated list; accept any entry */
                            char *list_copy = xstrdup(ctx->bot->allowed_chat_id);
                            if (list_copy) {
                                char *saveptr = NULL;
                                for (char *tok = strtok_r(list_copy, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
                                    while (*tok == ' ') tok++;
                                    char *end = tok + strlen(tok);
                                    while (end > tok && (end[-1] == ' ' || end[-1] == '\r' || end[-1] == '\n')) *--end = '\0';
                                    if (strcmp(tok, from_str) == 0) { sender_ok = true; break; }
                                }
                                free(list_copy);
                            }
                        }
                        if (!sender_ok) {
                            if (cb_id) {
                                JsonValue *ans_p = json_create_object();
                                json_obj_add(ans_p, "callback_query_id", json_create_string(cb_id));
                                json_obj_add(ans_p, "text", json_create_string("⛔ Unauthorized"));
                                JsonValue *ans_r = telegram_http_post(ctx->bot, "answerCallbackQuery", ans_p);
                                json_free(ans_p);
                                if (ans_r) json_free(ans_r);
                            }
                            continue;
                        }

                        // Only accept authorization decision if callback matches the message we just prompted
                        if (msg_id > 0 && cb_msg_id > 0 && (long)cb_msg_id != (long)msg_id) {
                            continue;
                        }

                        if (data) {
                            if (strcmp(data, "approve") == 0) {
                                decision = true;
                                answered = true;
                            } else if (strcmp(data, "deny") == 0) {
                                decision = false;
                                answered = true;
                            }

                            // Answer callback query
                            if (cb_id) {
                                JsonValue *ans_p = json_create_object();
                                json_obj_add(ans_p, "callback_query_id", json_create_string(cb_id));
                                json_obj_add(ans_p, "text", json_create_string(decision ? "Approved" : "Denied"));
                                JsonValue *ans_r = telegram_http_post(ctx->bot, "answerCallbackQuery", ans_p);
                                json_free(ans_p);
                                if (ans_r) json_free(ans_r);
                            }
                            break;
                        }
                    }
                }
            }
            json_free(up_resp);
        }
    }

    // Edit message with decision result
    if (msg_id > 0) {
        char edit_text[4096];
        char esc_args2[1024];
        telegram_html_escape(args ? args : "{}", esc_args2, sizeof(esc_args2));
        char esc_name2[128];
        telegram_html_escape(name ? name : "unknown", esc_name2, sizeof(esc_name2));
        snprintf(edit_text, sizeof(edit_text),
            "🛡️ <b>Security Gate:</b> %s\n"
            "<b>Tool:</b> <code>%s</code>\n"
            "<b>Decision:</b> %s",
            esc_name2, esc_args2, decision ? "✅ <b>APPROVED</b>" : "❌ <b>DENIED</b>");

        JsonValue *edit_p = json_create_object();
        json_obj_add(edit_p, "chat_id", json_create_string(ctx->current_chat_id));
        json_obj_add(edit_p, "message_id", json_create_number(msg_id));
        json_obj_add(edit_p, "text", json_create_string(edit_text));
        json_obj_add(edit_p, "parse_mode", json_create_string("HTML"));

        JsonValue *edit_r = telegram_http_post(ctx->bot, "editMessageText", edit_p);
        json_free(edit_p);
        if (edit_r) json_free(edit_r);
    }

    return decision;
}

void telegram_bot_run(TelegramBot *bot, BelyaHarness *harness) {
    if (!bot || !harness) return;

    bot->running = true;
    g_telegram_interrupted = false;
    signal(SIGINT, telegram_sig_handler);
    signal(SIGTERM, telegram_sig_handler);

    TelegramPromptContext prompt_ctx;
    prompt_ctx.bot = bot;
    memset(prompt_ctx.current_chat_id, 0, sizeof(prompt_ctx.current_chat_id));

    harness->permission_prompt_fn = telegram_permission_prompt_callback;
    harness->permission_userdata = &prompt_ctx;

    /* 1b: children left "running" by the previous process are paused so a tool
       can resume them; terminal children nobody will collect are removed.
       Exactly once, before the first fork of this process. */
    BelyaSubagentBootReport sub_boot = belya_subagent_boot(harness->agent);
    if (sub_boot.swept || sub_boot.collected || sub_boot.resumed || sub_boot.resume_failed) {
        printf("[subagents] boot: %zu paused, %zu collected, %zu resumed, %zu resume-failed\n",
               sub_boot.swept, sub_boot.collected, sub_boot.resumed, sub_boot.resume_failed);
    }

    printf("\033[1;32m=== Belya Telegram Bot Daemon Online (%s) ===\033[0m\n", belya_version_string());
    printf("Allowed Chat ID: \033[1;36m%s\033[0m\n", strlen(bot->allowed_chat_id) > 0 ? bot->allowed_chat_id : "[None - Zero Trust Mode]");
    printf("Model:           \033[1;33m%s\033[0m\n", harness->agent->gateway->model);
    printf("Listening for Telegram updates via long polling...\n\n");

    /* Sovereign Agent Hub C99 Unix-socket bridge: exposes this same harness to
       the hub's chat UI. Path is overridable for tests (BELYA_CHAT_SOCK);
       a bind failure is non-fatal — the Telegram daemon keeps running. */
    const char *chat_sock_env = getenv("BELYA_CHAT_SOCK");
    const char *chat_sock_path = (chat_sock_env && chat_sock_env[0]) ? chat_sock_env
                                                                    : "/run/agent-mesh/belya-chat.sock";
    BelyaChatBridgeCtx chat_bridge_ctx;
    ChatSocketServer *chat_bridge = belya_chat_bridge_start(harness, &chat_bridge_ctx, chat_sock_path, 0660);

    while (bot->running && !g_telegram_interrupted) {
        /* Serve one pending bridge request before the next Telegram long poll. */
        if (chat_bridge) belya_chat_bridge_poll(chat_bridge, harness, 0);
        belya_omnichannel_poll_env(harness);
        {
            size_t gc_now = belya_subagent_maybe_gc(harness->agent, belya_agent_monotonic_now(), BELYA_SUBAGENT_GC_INTERVAL_SECONDS);
            if (gc_now) printf("[subagents] gc: %zu collected\n", gc_now);
        }
        JsonValue *poll_p = json_create_object();
        json_obj_add(poll_p, "offset", json_create_number(bot->last_update_id + 1));
        /* 1s (not 5s): the long poll is the one blocking call in the loop, and a
           bridge request waiting behind it would otherwise stall up to 5s. */
        json_obj_add(poll_p, "timeout", json_create_number(1));

        JsonValue *poll_resp = telegram_http_post(bot, "getUpdates", poll_p);
        json_free(poll_p);

        if (!poll_resp) {
            sleep(2); // Network sleep
            continue;
        }

        JsonValue *updates = json_obj_get(poll_resp, "result");
        if (updates && updates->type == JSON_ARRAY) {
            for (size_t i = 0; i < updates->u.array.count; i++) {
                JsonValue *up = updates->u.array.items[i];
                long u_id = (long)json_obj_get_num(up, "update_id", 0);
                if (u_id > bot->last_update_id) {
                    bot->last_update_id = u_id;
                }

                JsonValue *msg = json_obj_get(up, "message");
                if (!msg) continue;

                JsonValue *chat = json_obj_get(msg, "chat");
                if (!chat) continue;

                double cid_num = json_obj_get_num(chat, "id", 0);
                char chat_id_str[64];
                snprintf(chat_id_str, sizeof(chat_id_str), "%.0f", cid_num);

                const char *text = json_obj_get_str(msg, "text");
                if (!text || strlen(text) == 0) continue;

                // Security Authorization Check
                if (!telegram_is_authorized(bot, chat_id_str)) {
                    printf("\033[1;31m[Security Alert] Blocked unauthorized message from Chat ID: %s\033[0m\n", chat_id_str);
                    char warn[256];
                    snprintf(warn, sizeof(warn), "⛔ <b>Access Denied:</b> Your Telegram Chat ID (<code>%s</code>) is not authorized on this VPS.", chat_id_str);
                    telegram_bot_send_message(bot, chat_id_str, warn);
                    continue;
                }

                snprintf(prompt_ctx.current_chat_id, sizeof(prompt_ctx.current_chat_id), "%s", chat_id_str);

                // Handle Telegram Commands
                if (strcmp(text, "/start") == 0 || strcmp(text, "/help") == 0) {
                    char welcome[8192];
                    snprintf(welcome, sizeof(welcome),
                        "🤖 <b>BelyaHarness Autonomous VPS Agent Online (Evolution 4.0)</b>\n\n"
                        "<b>Active Model:</b> <code>%s</code>\n"
                        "<b>CWD:</b> <code>%s</code>\n"
                        "<b>Context Messages:</b> <code>%zu (%zu estimated tokens)</code>\n\n"
                        "<b>Commands:</b>\n"
                        "/status - System status & token budget\n"
                        "/agents - Subagent children: status & spend\n"
                        "/cache - Prompt cache economics & hit rates\n"
                        "/tools - List registered VPS tools\n"
                        "/agency - Multi-agent orchestration pipeline\n"
                        "/skills - Search or inspect procedural skills\n"
                        "/checkpoint - Create Git & memory checkpoint\n"
                        "/rollback - Restore previous checkpoint\n"
                        "/timeline - Recent Gomaa timeline events\n"
                        "/sessions - Checkpointed sessions\n"
                        "/rules - Active repository rules\n"
                        "/clear - Clear conversation history\n"
                        "/compact - Compact older turns\n\n"
                        "Send any instructions directly to start autonomous execution!",
                        harness->agent->gateway->model, harness->cwd,
                        harness->agent->msg_count, belya_agent_total_tokens(harness->agent));
                    telegram_bot_send_message(bot, chat_id_str, welcome);
                    continue;
                }

                if (strncmp(text, "/turbo", 6) == 0) {
                    const char *arg = text + 6;
                    while (*arg == ' ') arg++;
                    char turbo_msg[320];
                    if (*arg == '\0') {
                        long left = (g_turbo_until > time(NULL)) ? (long)(g_turbo_until - time(NULL)) : 0;
                        if (access(turbo_state_path(), F_OK) == 0)
                            snprintf(turbo_msg, sizeof(turbo_msg),
                                "\u26a1 Turbo ON \u2014 permanent (survives restarts). ASK gates auto-approve, DENY still blocks.\n/turbo off to stop.");
                        else if (left > 0)
                            snprintf(turbo_msg, sizeof(turbo_msg),
                                "\u26a1 Turbo ON \u2014 %ld min left. ASK gates auto-approve, DENY still blocks.\n/turbo on = permanent, /turbo off = stop.",
                                left / 60);
                        else if (turbo_active())
                            snprintf(turbo_msg, sizeof(turbo_msg),
                                "\u26a1 Turbo ON \u2014 enabled via BELYA_TURBO environment. ASK gates auto-approve, DENY still blocks.");
                        else
                            snprintf(turbo_msg, sizeof(turbo_msg),
                                "Turbo OFF. ASK gates prompt with buttons.\n/turbo on = permanent, /turbo 30 = 30 min.");
                    } else if (strcmp(arg, "off") == 0) {
                        g_turbo_until = 0;
                        if (remove(turbo_state_path()) == 0)
                            snprintf(turbo_msg, sizeof(turbo_msg), "Turbo OFF. Approvals prompt again.");
                        else
                            snprintf(turbo_msg, sizeof(turbo_msg), "Turbo OFF. Approvals prompt again. (no state file to remove)");
                    } else if (strcmp(arg, "on") == 0 || strcmp(arg, "forever") == 0) {
                        FILE *f = fopen(turbo_state_path(), "w");
                        if (!f) {
                            snprintf(turbo_msg, sizeof(turbo_msg),
                                "Could not arm permanent turbo: cannot write %s.", turbo_state_path());
                        } else {
                            fputc('1', f);
                            fclose(f);
                            snprintf(turbo_msg, sizeof(turbo_msg),
                                "\u26a1 Turbo ON \u2014 permanent, survives restarts. ASK gates auto-approve, DENY still blocks.\n/turbo off to stop.");
                        }
                    } else {
                        long mins = strtol(arg, NULL, 10);
                        if (mins <= 0) mins = 30;
                        if (mins > 720) mins = 720;
                        g_turbo_until = time(NULL) + mins * 60;
                        snprintf(turbo_msg, sizeof(turbo_msg),
                            "\u26a1 Turbo ON for %ld min. ASK gates auto-approve, DENY still blocks.", mins);
                    }
                    telegram_bot_send_message(bot, chat_id_str, turbo_msg);
                    continue;
                }

                if (strcmp(text, "/status") == 0) {
                    size_t total_p = harness->agent->total_prompt_tokens;
                    size_t total_c = harness->agent->total_cached_tokens;
                    double hit_rate = (total_p > 0) ? ((double)total_c / (double)total_p * 100.0) : 0.0;
                    char status_msg[8192];
                    snprintf(status_msg, sizeof(status_msg),
                        "📊 <b>System Status (Evolution 4.0)</b>\n"
                        "• Model: <code>%s</code>\n"
                        "• CWD: <code>%s</code>\n"
                        "• Memory Table: <code>%s</code>\n"
                        "• Context: <code>%zu messages (%zu estimated tokens)</code>\n"
                        "• Prompt Caching: <code>%s</code>\n"
                        "• Cache Hit Rate: <code>%.2f%% (%zu / %zu tokens)</code>",
                        harness->agent->gateway->model, harness->cwd,
                        harness->agent->has_fts5 ? "SQLite FTS5 + Salience Ranking" : "Standard SQLite",
                        harness->agent->msg_count, belya_agent_total_tokens(harness->agent),
                        harness->agent->gateway->prompt_caching ? "Enabled" : "Disabled",
                        hit_rate, total_c, total_p);
                    telegram_bot_send_message(bot, chat_id_str, status_msg);
                    continue;
                }

                if (strcmp(text, "/agents") == 0 || strncmp(text, "/agents ", 8) == 0) {
                    size_t page = 1;
                    if (strlen(text) > 8) {
                        const char *num_str = text + 8;
                        while (*num_str == ' ') num_str++;
                        if (*num_str) {
                            char *end = NULL;
                            long n = strtol(num_str, &end, 10);
                            if (end == num_str || *end != '\0' || n < 1) {
                                telegram_bot_send_message(bot, chat_id_str,
                                    "Usage: /agents [page]");
                                continue;
                            }
                            page = (size_t)n;
                        }
                    }

                    BelyaSubagentAgentsPage pg;
                    memset(&pg, 0, sizeof(pg));
                    if (!belya_subagent_agents_page(harness->agent, page, 0, &pg)) {
                        telegram_bot_send_message(bot, chat_id_str,
                            "⚠️ Could not read the subagent table.");
                        continue;
                    }

                    /* Build header. */
                    char header[512];
                    if (pg.total == 0) {
                        snprintf(header, sizeof(header), "👷 <b>Subagent children</b>\n");
                    } else {
                        snprintf(header, sizeof(header),
                                 "👷 <b>Subagent children</b> · page %zu/%zu · %zu total\n",
                                 pg.page, pg.pages, pg.total);
                    }

                    /* HTML-escape body into heap. */
                    size_t esc_sz = strlen(pg.text) * 6 + 64;
                    char *escaped = malloc(esc_sz);
                    if (!escaped) {
                        telegram_bot_send_message(bot, chat_id_str, "⚠️ Memory allocation error.");
                        belya_subagent_agents_page_free(&pg);
                        continue;
                    }
                    {
                        size_t o = 0;
                        for (const unsigned char *p = (const unsigned char *)pg.text; *p && o + 8 < esc_sz; p++) {
                            if (*p == '<') { escaped[o++] = '&'; escaped[o++] = 'l'; escaped[o++] = 't'; escaped[o++] = ';'; }
                            else if (*p == '>') { escaped[o++] = '&'; escaped[o++] = 'g'; escaped[o++] = 't'; escaped[o++] = ';'; }
                            else if (*p == '&') { escaped[o++] = '&'; escaped[o++] = 'a'; escaped[o++] = 'm'; escaped[o++] = 'p'; escaped[o++] = ';'; }
                            else escaped[o++] = *p;
                        }
                        escaped[o] = '\0';
                    }

                    /* Build trailer for next page. */
                    char trailer[128];
                    trailer[0] = '\0';
                    if (pg.pages > 1) {
                        size_t next = (pg.page < pg.pages) ? pg.page + 1 : 1;
                        snprintf(trailer, sizeof(trailer), "\n/agents %zu for the next page", next);
                    }

                    telegram_send_pre_blocks(bot, chat_id_str, header, escaped, trailer);
                    free(escaped);
                    belya_subagent_agents_page_free(&pg);
                    continue;
                }

                if (strcmp(text, "/cache") == 0) {
                    size_t total_p = harness->agent->total_prompt_tokens;
                    size_t total_c = harness->agent->total_cached_tokens;
                    double hit_rate = (total_p > 0) ? ((double)total_c / (double)total_p * 100.0) : 0.0;
                    char cache_msg[512];
                    snprintf(cache_msg, sizeof(cache_msg),
                        "⚡ <b>Prompt Cache Economics</b>\n\n"
                        "• Prompt Tokens: <code>%zu</code>\n"
                        "• Completion Tokens: <code>%zu</code>\n"
                        "• Cached Tokens: <code>%zu</code>\n"
                        "• Cache Hit Rate: <b>%.2f%%</b>",
                        total_p, harness->agent->total_completion_tokens, total_c, hit_rate);
                    telegram_bot_send_message(bot, chat_id_str, cache_msg);
                    continue;
                }

                if (strncmp(text, "/skills", 7) == 0) {
                    const char *q = strlen(text) > 7 ? text + 7 : "";
                    while (*q == ' ') q++;
                    char *sk = belya_agent_search_skills(harness->agent, q);
                    telegram_bot_send_chunks(bot, chat_id_str, sk ? sk : "No skills found.");
                    if (sk) free(sk);
                    continue;
                }

                if (strncmp(text, "/checkpoint", 11) == 0) {
                    const char *lbl = strlen(text) > 11 ? text + 11 : "";
                    while (*lbl == ' ') lbl++;
                    if (belya_agent_create_checkpoint(harness->agent, strlen(lbl) > 0 ? lbl : "telegram_manual")) {
                        telegram_bot_send_message(bot, chat_id_str, "✅ Checkpoint created successfully.");
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "❌ Failed to create checkpoint.");
                    }
                    continue;
                }

                if (strncmp(text, "/rollback", 9) == 0) {
                    const char *cid = strlen(text) > 9 ? text + 9 : "";
                    while (*cid == ' ') cid++;
                    if (belya_agent_rollback_to_checkpoint(harness->agent, strlen(cid) > 0 ? cid : NULL)) {
                        char rmsg[128];
                        snprintf(rmsg, sizeof(rmsg), "⏪ Rollback completed. %zu messages active.", harness->agent->msg_count);
                        telegram_bot_send_message(bot, chat_id_str, rmsg);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "❌ Rollback failed (no checkpoint found).");
                    }
                    continue;
                }

                if (strcmp(text, "/timeline") == 0) {
                    char *tl = belya_agent_get_timeline(harness->agent, 10);
                    telegram_bot_send_chunks(bot, chat_id_str, tl ? tl : "No timeline entries yet.");
                    free(tl);
                    continue;
                }

                if (strcmp(text, "/sessions") == 0) {
                    char *sess_list = belya_agent_list_sessions(harness->agent);
                    telegram_bot_send_chunks(bot, chat_id_str, sess_list ? sess_list : "No sessions recorded yet.");
                    free(sess_list);
                    continue;
                }

                if (strncmp(text, "/save", 5) == 0) {
                    const char *sid = strlen(text) > 5 ? text + 5 : "telegram_session";
                    while (*sid == ' ') sid++;
                    if (strlen(sid) == 0) sid = "telegram_session";
                    if (belya_agent_save_session(harness->agent, sid, sid)) {
                        char smsg[256];
                        snprintf(smsg, sizeof(smsg), "💾 Session <code>%.128s</code> saved to database.", sid);
                        telegram_bot_send_message(bot, chat_id_str, smsg);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "❌ Failed to save session.");
                    }
                    continue;
                }

                if (strncmp(text, "/resume", 7) == 0) {
                    const char *sid = strlen(text) > 7 ? text + 7 : "";
                    while (*sid == ' ') sid++;
                    if (strlen(sid) > 0) {
                        if (belya_agent_load_session(harness->agent, sid)) {
                            char rmsg[256];
                            snprintf(rmsg, sizeof(rmsg), "📂 Session <code>%.128s</code> loaded (%zu messages restored).", sid, harness->agent->msg_count);
                            telegram_bot_send_message(bot, chat_id_str, rmsg);
                        } else {
                            telegram_bot_send_message(bot, chat_id_str, "❌ Session not found.");
                        }
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "Usage: /resume <session_id>");
                    }
                    continue;
                }

                if (strcmp(text, "/reflect") == 0) {
                    char *ref = belya_agent_reflect_and_distill(harness->agent);
                    telegram_bot_send_chunks(bot, chat_id_str, ref ? ref : "No reflection available yet.");
                    free(ref);
                    continue;
                }

                if (strcmp(text, "/tools") == 0) {
                    DynString td = dyn_str_new();
                    dyn_str_appendf(&td, "🛠️ <b>Registered Tools (%zu):</b>\n\n", harness->tool_count);
                    for (size_t t = 0; t < harness->tool_count; t++) {
                        const char *origin = harness->tools[t].mcp_client ? " [MCP]" : (harness->tools[t].custom_script_path ? " [Custom]" : "");
                        dyn_str_appendf(&td, "• <code>%s</code> [%s]%s: %s\n",
                            harness->tools[t].name,
                            harness->tools[t].security == PERM_ALLOW ? "ALLOW" : "ASK",
                            origin,
                            t < harness->agent->schema_count ? harness->agent->schemas[t].description : "");
                    }
                    telegram_bot_send_chunks(bot, chat_id_str, td.data);
                    dyn_str_free(&td);
                    continue;
                }

                if (strcmp(text, "/clear") == 0 || strcmp(text, "/reset") == 0 || strcmp(text, "/new") == 0) {
                    belya_agent_clear_history(harness->agent);
                    belya_agent_save_session(harness->agent, "telegram_active", "Active Telegram Session");
                    telegram_bot_send_message(bot, chat_id_str, "🧹 Session reset. Conversation history cleared (system prompt and persistent SQLite memory preserved).");
                    continue;
                }

                if (strcmp(text, "/compact") == 0) {
                    belya_agent_compact_history(harness->agent, 10);
                    char cmsg[128];
                    snprintf(cmsg, sizeof(cmsg), "📦 History compacted to %zu messages.", harness->agent->msg_count);
                    telegram_bot_send_message(bot, chat_id_str, cmsg);
                    continue;
                }

                if (strcmp(text, "/restart") == 0) {
                    telegram_bot_send_message(bot, chat_id_str, "🔄 Reloading Belya service via systemd (launching updated binary)...");
                    sleep(1);
                    exit(0); // Systemd Restart=always will relaunch immediately with freshly compiled binary
                }

                if (strncmp(text, "/agency", 7) == 0) {
                    const char *task = strlen(text) > 7 ? text + 7 : "";
                    while (*task == ' ') task++;
                    if (strlen(task) == 0) {
                        char *manifests = belya_agent_list_manifests(harness->agent);
                        DynString resp = dyn_str_new();
                        dyn_str_append(&resp, "🏛️ <b>Belya Agency Architecture:</b>\n\n");
                        dyn_str_append(&resp, manifests ? manifests : "No subagents registered.\n");
                        dyn_str_append(&resp, "\nUsage: <code>/agency &lt;task description&gt;</code>");
                        telegram_bot_send_chunks(bot, chat_id_str, resp.data);
                        dyn_str_free(&resp);
                        if (manifests) free(manifests);
                    } else {
                        telegram_bot_send_message(bot, chat_id_str, "🚀 Dispatching Belya Agency Chief-of-Staff triage and pipeline...");
                        char **pipeline = NULL;
                        size_t count = 0;
                        char *direct = NULL;
                        belya_agency_triage(harness, task, &pipeline, &count, &direct);
                        if (direct) {
                            telegram_bot_send_message(bot, chat_id_str, direct);
                            free(direct);
                        } else if (count > 0) {
                            char *report = belya_agency_execute_pipeline(harness, task, (const char **)pipeline, count);
                            if (report) {
                                telegram_bot_send_chunks(bot, chat_id_str, report);
                                free(report);
                            }
                        }
                        if (pipeline) {
                            for (size_t k = 0; k < count; k++) free(pipeline[k]);
                            free(pipeline);
                        }
                    }
                    continue;
                }

                // Process User Turn
                printf("\033[1;35m[Telegram Input from %s]:\033[0m %s\n", chat_id_str, text);
                belya_agent_add_message(harness->agent, "user", text);

                bool turn_running = true;
                int max_steps = telegram_step_budget();
                printf("[Telegram] step budget: %d steps for this message\n", max_steps);
                double status_msg_id = 0;
                char last_status_text[256] = {0};
                char *final_response_text = NULL;
                DynString accum_content = dyn_str_new();

                TelegramStream sctx;
                memset(&sctx, 0, sizeof(sctx));
                sctx.bot = bot;
                /* Deliver only the finished answer. Streaming intermediate
                   content put investigation narration into the chat; the
                   per-step typing action still shows progress. */
                sctx.disabled = true;
                snprintf(sctx.chat_id, sizeof(sctx.chat_id), "%s", chat_id_str);
                sctx.buf = dyn_str_new();
                if (harness->agent && harness->agent->gateway) {
                    harness->agent->gateway->stream_cb = telegram_stream_cb;
                    harness->agent->gateway->stream_userdata = &sctx;
                }

                belya_harness_reset_turn_state(harness);

                while (turn_running && max_steps-- > 0 && !g_telegram_interrupted) {
                    telegram_bot_send_chat_action(bot, chat_id_str, "typing");
                    ModelGatewayResponse resp = belya_agent_step(harness->agent);

                    if (resp.content && strlen(resp.content) > 0) {
                        if (!resp.has_tool_call) {
                            // Check verification guard before concluding
                            if (harness->files_modified_in_turn && !harness->verification_performed_in_turn && !harness->verification_guard_tripped && max_steps > 1) {
                                harness->verification_guard_tripped = true;
                                belya_agent_add_message(harness->agent, "user",
                                    "[HARNESS VERIFICATION GUARD]: Files were modified during this turn, but no test, build, or verification command has been executed. "
                                    "Run a verification step (e.g. compile, run tests, or inspect diff) to verify the changes before concluding.");
                                model_gateway_response_free(&resp);
                                continue;
                            }
                            // Pure conversational response - save as final
                            if (final_response_text) free(final_response_text);
                            final_response_text = xstrdup(resp.content);
                            turn_running = false;
                        } else {
                            // Accumulate reasoning and partial explanations alongside tool calls
                            if (accum_content.len > 0) dyn_str_append(&accum_content, "\n\n");
                            dyn_str_append(&accum_content, resp.content);
                        }
                    } else if (!resp.has_tool_call) {
                        if (harness->files_modified_in_turn && !harness->verification_performed_in_turn && !harness->verification_guard_tripped && max_steps > 1) {
                            harness->verification_guard_tripped = true;
                            belya_agent_add_message(harness->agent, "user",
                                "[HARNESS VERIFICATION GUARD]: Files were modified during this turn, but no test, build, or verification command has been executed. "
                                "Run a verification step (e.g. compile, run tests, or inspect diff) to verify the changes before concluding.");
                            model_gateway_response_free(&resp);
                            continue;
                        }
                        turn_running = false;
                    }

                    if (resp.has_tool_call) {
                        // The model dispatched one or more tool calls
                        for (size_t k = 0; k < resp.tool_call_count; k++) {
                            ModelParsedToolCall *tc = &resp.tool_calls[k];
                            printf("[Bot Tool Call]: %s(%s)\n", tc->name, tc->arguments_json);

                            // Update Ephemeral Status Message in-place (no chat log pollution)
                            char status_buf[256];
                            snprintf(status_buf, sizeof(status_buf), "⚡ Running `%s`...", tc->name);

                            if (status_msg_id == 0) {
                                status_msg_id = telegram_bot_send_status_message(bot, chat_id_str, status_buf);
                                snprintf(last_status_text, sizeof(last_status_text), "%s", status_buf);
                            } else if (strcmp(last_status_text, status_buf) != 0) {
                                telegram_bot_edit_message(bot, chat_id_str, status_msg_id, status_buf);
                                snprintf(last_status_text, sizeof(last_status_text), "%s", status_buf);
                            }

                            BelyaRegisteredTool *matched = NULL;
                            for (size_t t = 0; t < harness->tool_count; t++) {
                                if (strcmp(harness->tools[t].name, tc->name) == 0) {
                                    matched = &harness->tools[t];
                                    break;
                                }
                            }

                            if (!matched) {
                                belya_agent_add_tool_result(harness->agent, tc->id, tc->name, "Error: Unknown tool.");
                                continue;
                            }

                            /* Call-level authorisation: judge the arguments, not just the
                               registry tier. Every tool is registered PERM_ALLOW, so on this
                               path the classifier is the only thing between the model and a
                               destructive root command. Mirrors belya_harness.c:6178. */
                            PermTier call_tier = belya_harness_permission_gate(harness, tc->name, tc->arguments_json);
                            {
                                int turbo = turbo_active();
                                call_tier = permission_apply_turbo(call_tier, turbo);
                                /* One line per gated call: without it the journal shows
                                 * nothing at all about why a tool ran or was refused. */
                                fprintf(stderr, "[perm] tool=%s tier=%s turbo=%d\n",
                                        tc->name, permission_tier_name(call_tier), turbo);
                            }
                            if (matched->security == PERM_DENY || call_tier == PERM_TIER_DENY) {
                                belya_agent_add_tool_result(harness->agent, tc->id, tc->name,
                                    "Error: Tool blocked by security policy (destructive or out-of-workspace call).");
                                continue;
                            }

                            if (matched->security == PERM_ASK_USER || call_tier == PERM_TIER_ASK) {
                                bool permitted = false;
                                if (harness->permission_prompt_fn) {
                                    permitted = harness->permission_prompt_fn(harness, tc->name, tc->arguments_json, harness->permission_userdata);
                                }
                                if (!permitted) {
                                    belya_agent_add_tool_result(harness->agent, tc->id, tc->name, "Error: User denied permission for this tool call.");
                                    continue;
                                }
                            }

                            JsonValue *args_parsed = json_parse(tc->arguments_json);
                            if (!args_parsed) {
                                /* Truncated stream, unescaped quote, or a null
                                   arguments field: dispatching with empty args
                                   runs the tool against nothing. Refuse instead. */
                                belya_agent_add_tool_result(harness->agent, tc->id, tc->name,
                                    "Error: tool call arguments were not valid JSON (possibly truncated); nothing was executed.");
                                continue;
                            }
                            char *obs = NULL;
                            g_active_custom_script_path = matched->custom_script_path;
                            if (matched->mcp_client) {
                                obs = mcp_client_call_tool(matched->mcp_client, tc->name, args_parsed);
                            } else if (matched->callback) {
                                obs = matched->callback(harness->agent, args_parsed);
                            }
                            g_active_custom_script_path = NULL;
                            json_free(args_parsed);

                            char *breaker_alert = NULL;
                            bool tripped = belya_harness_record_tool_observation(harness, tc->name, tc->arguments_json, obs, &breaker_alert);
                            (void)tripped; /* breaker state is consumed via breaker_alert below */
                            const char *final_obs = breaker_alert ? breaker_alert : (obs ? obs : "Error: tool returned no result");

                            belya_agent_add_tool_result(harness->agent, tc->id, tc->name, final_obs);
                            if (breaker_alert) free(breaker_alert);
                            if (obs) free(obs);
                        }
                    }
                    model_gateway_response_free(&resp);

                    // If steps are running out, trigger forced synthesis with tools disabled
                    if (turn_running && (max_steps <= 1 || g_telegram_interrupted)) {
                        telegram_bot_send_chat_action(bot, chat_id_str, "typing");
                        ModelGatewayResponse final_resp = belya_agent_step_forced_text(
                            harness->agent,
                            "Report the outcome to the user now in plain conversational language: what you found or did, and anything still unfinished. Do not call tools. No code, no file paths, no step list, no telemetry - 1 to 5 short sentences."
                        );
                        if (final_resp.content && strlen(final_resp.content) > 0) {
                            if (final_response_text) free(final_response_text);
                            final_response_text = xstrdup(final_resp.content);
                        }
                        model_gateway_response_free(&final_resp);
                        turn_running = false;
                        break;
                    }
                }

                // Clean up ephemeral status message and send the clean final response
                if (status_msg_id > 0) {
                    telegram_bot_delete_message(bot, chat_id_str, status_msg_id);
                }

                if (harness->agent && harness->agent->gateway) {
                    harness->agent->gateway->stream_cb = NULL;
                    harness->agent->gateway->stream_userdata = NULL;
                }

                const char *final_text = (final_response_text && final_response_text[0])
                                             ? final_response_text
                                             : (accum_content.len > 0 ? accum_content.data : NULL);
                bool delivered = false;
                if (sctx.msg_id > 0 && final_text) {
                    /* Identical text means the last streamed edit already holds it;
                     * editing again would earn "message is not modified". */
                    if (sctx.buf.len > 0 && strcmp(sctx.buf.data, final_text) == 0) {
                        delivered = true;
                    } else {
                        char *html = telegram_render_html(final_text);
                        if (html && strlen(html) <= 3900 &&
                            tg_edit_html(bot, chat_id_str, sctx.msg_id, html)) {
                            delivered = true;
                        }
                        free(html);
                    }
                }
                if (!delivered) {
                    /* Send first, then remove the provisional message: deleting
                     * before a successful send loses the answer entirely if the
                     * resend also fails (429, parse rejection). */
                    bool sent = final_text ? telegram_bot_send_rich(bot, chat_id_str, final_text) : false;
                    if (sent && sctx.msg_id > 0) {
                        telegram_bot_delete_message(bot, chat_id_str, sctx.msg_id);
                        delivered = true;
                    }
                }
                if (!delivered && !final_text) {
                    telegram_bot_send_message(bot, chat_id_str, "Action completed.");
                }

                if (final_response_text) free(final_response_text);
                dyn_str_free(&sctx.buf);
                dyn_str_free(&accum_content);

                // Auto-persist active session to SQLite so conversations survive restarts
                if (harness && harness->agent && harness->agent->db) {
                    belya_agent_save_session(harness->agent, "telegram_active", "Active Telegram Session");
                }

            }

        }
        json_free(poll_resp);
    }

    printf("\033[1;33m[Telegram Bot] Service shutting down gracefully.\033[0m\n");

    if (chat_bridge) belya_chat_bridge_stop(chat_bridge);

    /* Phase 1c.1: do not let a background child outlive the agent it writes
       through. Give in-flight children a bounded window; anything still running
       is swept to "paused" at the next boot, so nothing is lost. */
    if (!belya_subagent_background_drain(2000)) {
        fprintf(stderr, "[subagents] shutdown: background children still running\n");
    }
}

void telegram_bot_stop(TelegramBot *bot) {
    if (bot) bot->running = false;
}

void telegram_bot_free(TelegramBot *bot) {
    if (!bot) return;
    if (bot->bot_token) free(bot->bot_token);
    if (bot->allowed_chat_id) free(bot->allowed_chat_id);
    free(bot);
}
