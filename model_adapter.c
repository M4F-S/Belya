#include "secrets_keystore.h"
#include "common.h"
#include "model_adapter.h"
#include <curl/curl.h>
#include <unistd.h>

/* Streaming debug echo: only when stdout is a terminal (CLI), never in a
 * daemon, where stdout is the journal. Reasoning in particular must not be
 * sprayed into logs a human reads. */
static bool stream_echo_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("BELYA_STREAM_ECHO");
        cached = (e && e[0] == '1') ? 1 : (isatty(STDOUT_FILENO) ? 1 : 0);
    }
    return cached == 1;
}

typedef struct {
    ModelGateway *gw;
    DynString line_buf;
    DynString accum_content;
    DynString accum_reasoning;
    DynString raw_fallback;
    ModelParsedToolCall *tool_calls;
    size_t tool_call_count;
    size_t tool_call_cap;
    bool has_tool_call;
    size_t prompt_tokens;
    size_t completion_tokens;
    size_t cached_tokens;
    bool printed_reasoning_header;
    bool printed_content_header;
    long retry_after_sec;   /* from the Retry-After header, 0 when absent */
    bool inside_think_tag;
} StreamContext;

/* Providers say how long to wait on 429. Ignoring it earns another 429. */
static size_t curl_header_cb(char *buf, size_t size, size_t nitems, void *userdata) {
    StreamContext *ctx = (StreamContext *)userdata;
    size_t n = size * nitems;
    if (ctx && n > 12 && strncasecmp(buf, "retry-after:", 12) == 0) {
        long v = strtol(buf + 12, NULL, 10);
        if (v > 0) ctx->retry_after_sec = v;
    }
    return n;
}

static void stream_process_line(StreamContext *ctx, const char *line) {
    if (!line || strlen(line) == 0) return;
    if (strncmp(line, "data: [DONE]", 12) == 0) return;
    if (strncmp(line, "data: ", 6) != 0) return;

    const char *json_payload = line + 6;
    JsonValue *root = json_parse(json_payload);
    if (!root) return;

    JsonValue *usage = json_obj_get(root, "usage");
    if (usage) {
        ctx->prompt_tokens = (size_t)json_obj_get_num(usage, "prompt_tokens", (double)ctx->prompt_tokens);
        ctx->completion_tokens = (size_t)json_obj_get_num(usage, "completion_tokens", (double)ctx->completion_tokens);
        JsonValue *ptd = json_obj_get(usage, "prompt_tokens_details");
        if (ptd) {
            ctx->cached_tokens = (size_t)json_obj_get_num(ptd, "cached_tokens", (double)ctx->cached_tokens);
        }
    }

    JsonValue *delta = NULL;
    JsonValue *choices = json_obj_get(root, "choices");
    if (choices && choices->type == JSON_ARRAY && choices->u.array.count > 0) {
        JsonValue *choice = choices->u.array.items[0];
        delta = json_obj_get(choice, "delta");
    } else {
        delta = json_obj_get(root, "delta");
    }

    if (delta) {
        // 1. Reasoning Tokens (DeepSeek, Claude 3.7 Thinking, OpenRouter)
        const char *reasoning = json_obj_get_str(delta, "reasoning_content");
        if (!reasoning) reasoning = json_obj_get_str(delta, "thinking");
        if (!reasoning) reasoning = json_obj_get_str(delta, "reasoning");
        if (reasoning && strlen(reasoning) > 0) {
            dyn_str_append(&ctx->accum_reasoning, reasoning);
            if (ctx->gw->stream_cb) {
                ctx->gw->stream_cb(reasoning, true, ctx->gw->stream_userdata);
            } else if (stream_echo_enabled()) {
                if (!ctx->printed_reasoning_header) {
                    printf("\n\033[0;36m[Reasoning]:\033[0m\n");
                    ctx->printed_reasoning_header = true;
                }
                printf("\033[0;36m%s\033[0m", reasoning);
                fflush(stdout);
            }
        }

        // 2. Content Tokens (with DeepSeek <think> / </think> tag isolation)
        const char *content = json_obj_get_str(delta, "content");
        if (!content) content = json_obj_get_str(delta, "text");
        if (content && strlen(content) > 0) {
            const char *cp = content;
            while (*cp) {
                if (!ctx->inside_think_tag) {
                    const char *t_start = strstr(cp, "<think>");
                    if (t_start) {
                        if (t_start > cp) {
                            dyn_str_append_len(&ctx->accum_content, cp, (size_t)(t_start - cp));
                            if (ctx->gw->stream_cb) {
                                char *pchunk = malloc((size_t)(t_start - cp) + 1);
                                if (pchunk) {
                                    memcpy(pchunk, cp, (size_t)(t_start - cp));
                                    pchunk[t_start - cp] = '\0';
                                    ctx->gw->stream_cb(pchunk, false, ctx->gw->stream_userdata);
                                    free(pchunk);
                                }
                            } else if (stream_echo_enabled()) {
                                if (ctx->printed_reasoning_header && !ctx->printed_content_header) {
                                    printf("\n\n\033[1;34m[Belya]\033[0m\n");
                                    ctx->printed_content_header = true;
                                }
                                fwrite(cp, 1, (size_t)(t_start - cp), stdout);
                                fflush(stdout);
                            }
                        }
                        ctx->inside_think_tag = true;
                        cp = t_start + 7; // skip "<think>"
                    } else {
                        dyn_str_append(&ctx->accum_content, cp);
                        if (ctx->gw->stream_cb) {
                            ctx->gw->stream_cb(cp, false, ctx->gw->stream_userdata);
                        } else if (stream_echo_enabled()) {
                            if (ctx->printed_reasoning_header && !ctx->printed_content_header) {
                                printf("\n\n\033[1;34m[Belya]\033[0m\n");
                                ctx->printed_content_header = true;
                            }
                            printf("%s", cp);
                            fflush(stdout);
                        }
                        break;
                    }
                } else {
                    const char *t_end = strstr(cp, "</think>");
                    if (t_end) {
                        if (t_end > cp) {
                            dyn_str_append_len(&ctx->accum_reasoning, cp, (size_t)(t_end - cp));
                            if (ctx->gw->stream_cb) {
                                char *rchunk = malloc((size_t)(t_end - cp) + 1);
                                if (rchunk) {
                                    memcpy(rchunk, cp, (size_t)(t_end - cp));
                                    rchunk[t_end - cp] = '\0';
                                    ctx->gw->stream_cb(rchunk, true, ctx->gw->stream_userdata);
                                    free(rchunk);
                                }
                            } else if (stream_echo_enabled()) {
                                if (!ctx->printed_reasoning_header) {
                                    printf("\n\033[0;36m[Reasoning]:\033[0m\n");
                                    ctx->printed_reasoning_header = true;
                                }
                                fwrite(cp, 1, (size_t)(t_end - cp), stdout);
                                fflush(stdout);
                            }
                        }
                        ctx->inside_think_tag = false;
                        cp = t_end + 8; // skip "</think>"
                    } else {
                        dyn_str_append(&ctx->accum_reasoning, cp);
                        if (ctx->gw->stream_cb) {
                            ctx->gw->stream_cb(cp, true, ctx->gw->stream_userdata);
                        } else if (stream_echo_enabled()) {
                            if (!ctx->printed_reasoning_header) {
                                printf("\n\033[0;36m[Reasoning]:\033[0m\n");
                                ctx->printed_reasoning_header = true;
                            }
                            printf("\033[0;36m%s\033[0m", cp);
                            fflush(stdout);
                        }
                        break;
                    }
                }
            }
        }

            // 3. Tool Calls Delta
            JsonValue *tc_arr = json_obj_get(delta, "tool_calls");
            if (tc_arr && tc_arr->type == JSON_ARRAY) {
                ctx->has_tool_call = true;
                for (size_t i = 0; i < tc_arr->u.array.count; i++) {
                    JsonValue *tc_item = tc_arr->u.array.items[i];
                    double idx_d = json_obj_get_num(tc_item, "index", (double)ctx->tool_call_count);
                    if (idx_d < 0 || idx_d > 65535) idx_d = (double)ctx->tool_call_count; /* M4: clamp server-controlled index */
                    size_t idx = (size_t)idx_d;
                    
                    if (idx >= ctx->tool_call_cap) {
                        size_t new_cap = idx + 4;
                        void *tmp = realloc(ctx->tool_calls, sizeof(ModelParsedToolCall) * new_cap);
                        if (!tmp) {
                            fprintf(stderr, "[Fatal] Out of memory reallocating tool_calls in stream parser\n");
                            abort();
                        }
                        ctx->tool_calls = tmp;
                        for (size_t k = ctx->tool_call_cap; k < new_cap; k++) {
                            memset(&ctx->tool_calls[k], 0, sizeof(ModelParsedToolCall));
                        }
                        ctx->tool_call_cap = new_cap;
                    }
                    if (idx >= ctx->tool_call_count) {
                        ctx->tool_call_count = idx + 1;
                    }

                    const char *t_id = json_obj_get_str(tc_item, "id");
                    if (t_id) {
                        if (ctx->tool_calls[idx].id) free(ctx->tool_calls[idx].id);
                        ctx->tool_calls[idx].id = xstrdup(t_id);
                    } else if (!ctx->tool_calls[idx].id) {
                        ctx->tool_calls[idx].id = xstrdup("call_default");
                    }

                    JsonValue *fn = json_obj_get(tc_item, "function");
                    if (fn) {
                        const char *f_name = json_obj_get_str(fn, "name");
                        if (f_name) {
                            if (!ctx->tool_calls[idx].name) {
                                ctx->tool_calls[idx].name = xstrdup(f_name);
                            } else {
                                size_t old_nlen = strlen(ctx->tool_calls[idx].name);
                                size_t add_nlen = strlen(f_name);
                                char *ntmp = realloc(ctx->tool_calls[idx].name, old_nlen + add_nlen + 1);
                                if (!ntmp) {
                                    fprintf(stderr, "[Fatal] Out of memory appending tool name\n");
                                    abort();
                                }
                                memcpy(ntmp + old_nlen, f_name, add_nlen + 1);
                                ctx->tool_calls[idx].name = ntmp;
                            }
                        }
                        const char *f_args = json_obj_get_str(fn, "arguments");
                        if (f_args) {
                            if (!ctx->tool_calls[idx].arguments_json) {
                                ctx->tool_calls[idx].arguments_json = xstrdup(f_args);
                            } else {
                                size_t old_alen = strlen(ctx->tool_calls[idx].arguments_json);
                                size_t add_alen = strlen(f_args);
                                char *atmp = realloc(ctx->tool_calls[idx].arguments_json, old_alen + add_alen + 1);
                                if (!atmp) {
                                    fprintf(stderr, "[Fatal] Out of memory appending tool arguments\n");
                                    abort();
                                }
                                memcpy(atmp + old_alen, f_args, add_alen + 1);
                                ctx->tool_calls[idx].arguments_json = atmp;
                            }
                        }
                    }
                }
            }
        }

    json_free(root);
}

static size_t curl_stream_sink_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    StreamContext *ctx = (StreamContext *)userdata;
    const char *p = (const char *)ptr;
    dyn_str_append_len(&ctx->raw_fallback, p, total);

    for (size_t i = 0; i < total; i++) {
        char c = p[i];
        if (c == '\n') {
            stream_process_line(ctx, ctx->line_buf.data);
            dyn_str_clear(&ctx->line_buf);
        } else if (c != '\r') {
            char tmp[2] = {c, '\0'};
            dyn_str_append(&ctx->line_buf, tmp);
        }
    }
    return total;
}

static size_t curl_sink_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    DynString *ds = (DynString *)userdata;
    dyn_str_append_len(ds, (const char *)ptr, total);
    return total;
}

/* Build the exact JSON body a chat-completion call would POST. Shared by the
   live HTTP path (openai_chat_complete_inner) and `belya --dump-prompt`, so the
   dump is the request the harness would really send, not a reconstruction.
   The messages/tools arrays are borrowed, never owned: the wrapper drops the
   shared references before freeing itself. Caller frees the returned string. */
char *model_gateway_build_request_json(ModelGateway *self, const JsonValue *messages_json,
                                       const JsonValue *tools_schema, const char *mod, const char *ep) {
    if (!self || !messages_json) return NULL;

    JsonValue *payload = json_create_object();
    if (!payload) return NULL;
    json_obj_add(payload, "model", json_create_string(mod ? mod : "hermes-3"));
    json_obj_add(payload, "messages", (JsonValue *)messages_json); // Shared reference
    if (tools_schema && tools_schema->type == JSON_ARRAY && tools_schema->u.array.count > 0) {
        if (!mod || strstr(mod, "deepseek-r1") == NULL) {
            json_obj_add(payload, "tools", (JsonValue *)tools_schema);
            json_obj_add(payload, "tool_choice", json_create_string("auto"));
        }
    }
    if (self->streaming) {
        json_obj_add(payload, "stream", json_create_bool(true));
        /* Request usage in SSE stream chunks */
        JsonValue *stream_opts = json_create_object();
        json_obj_add(stream_opts, "include_usage", json_create_bool(true));
        json_obj_add(payload, "stream_options", stream_opts);
    }
    if (ep && (strstr(ep, "localhost:11434") != NULL || strstr(ep, "127.0.0.1:11434") != NULL)) {
        const char *ctx_env = getenv("MODEL_NUM_CTX");
        int num_ctx = (ctx_env && atoi(ctx_env) > 0) ? atoi(ctx_env) : 8192;
        JsonValue *opts = json_create_object();
        json_obj_add(opts, "num_ctx", json_create_number((double)num_ctx));
        json_obj_add(payload, "options", opts);
    }

    if (self->thinking_budget_tokens > 0) {
        JsonValue *thk = json_create_object();
        json_obj_add(thk, "type", json_create_string("enabled"));
        json_obj_add(thk, "budget_tokens", json_create_number((double)self->thinking_budget_tokens));
        json_obj_add(payload, "thinking", thk);
    }

    char *json_body = json_serialize(payload);

    // Detach shared references safely by key before freeing root wrapper
    for (size_t i = 0; i < payload->u.object.count; i++) {
        if (payload->u.object.members[i].key &&
            (strcmp(payload->u.object.members[i].key, "messages") == 0 ||
             strcmp(payload->u.object.members[i].key, "tools") == 0)) {
            payload->u.object.members[i].value = NULL;
        }
    }
    json_free(payload);
    return json_body;
}

static ModelGatewayResponse openai_chat_complete_inner(ModelGateway *self, const JsonValue *messages_json, const JsonValue *tools_schema,
                                                       const char *ep, const char *key, const char *mod, bool has_fallback) {
    ModelGatewayResponse res = {0};
    if (!ep || strlen(ep) == 0) {
        res.content = xstrdup("Error: No endpoint configured for this tier.");
        return res;
    }

    char *json_body = model_gateway_build_request_json(self, messages_json, tools_schema, mod, ep);

    int max_attempts = self->max_retries > 0 ? self->max_retries : 1;
    unsigned int sleep_sec = 1;

    for (int attempt = 0; attempt < max_attempts; attempt++) {
        if (!self->curl_handle) {
            self->curl_handle = curl_easy_init();
        }
        CURL *curl = (CURL *)self->curl_handle;
        if (!curl) {
            res.content = xstrdup("System Error: Failed to initialize libcurl.");
            free(json_body);
            return res;
        }
        curl_easy_reset(curl); // Resets options while preserving live TCP/TLS connection & DNS cache
        curl_easy_setopt(curl, CURLOPT_USERAGENT,
                         self->user_agent ? self->user_agent : "BelyaAgent/4.0 (Autonomous C99 Engine)");

        struct curl_slist *headers = NULL;
        headers = curl_slist_append(headers, "Content-Type: application/json");

        char auth_header[512];
        if (ep && strstr(ep, "api.anthropic.com") != NULL) {
            char anthropic_key[512];
            snprintf(anthropic_key, sizeof(anthropic_key), "x-api-key: %s", (key && strcmp(key, "none") != 0) ? key : "");
            headers = curl_slist_append(headers, anthropic_key);
            headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
            if (self->prompt_caching) {
                headers = curl_slist_append(headers, "anthropic-beta: prompt-caching-2024-07-31");
            }
        } else if (key && strlen(key) > 0 && strcmp(key, "none") != 0) {
            snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", key);
            headers = curl_slist_append(headers, auth_header);
            if (self->prompt_caching && ep && strstr(ep, "anthropic") != NULL) {
                headers = curl_slist_append(headers, "anthropic-beta: prompt-caching-2024-07-31");
            }
        }

        if (ep && strstr(ep, "openrouter.ai") != NULL) {
            headers = curl_slist_append(headers, "HTTP-Referer: https://github.com/M4F-S/Belya");
            headers = curl_slist_append(headers, "X-Title: Belya Agent");
        }

        if (ep && strstr(ep, "opencode.ai") != NULL) {
            const char *oc_sess = getenv("OPENCODE_SESSION_ID");
            char sess_hdr[256];
            snprintf(sess_hdr, sizeof(sess_hdr), "x-opencode-session: %s", (oc_sess && strlen(oc_sess) > 0) ? oc_sess : "belya-agent-session");
            headers = curl_slist_append(headers, sess_hdr);
        }

        long timeout = self->timeout_sec > 0 ? (long)self->timeout_sec : 60L;
        curl_easy_setopt(curl, CURLOPT_URL, ep);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

        StreamContext stream_ctx;
        memset(&stream_ctx, 0, sizeof(StreamContext));
        stream_ctx.gw = self;
        stream_ctx.line_buf = dyn_str_new();
        stream_ctx.accum_content = dyn_str_new();
        stream_ctx.accum_reasoning = dyn_str_new();
        stream_ctx.raw_fallback = dyn_str_new();
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &stream_ctx);

        DynString non_stream_body = dyn_str_new();

        if (self->streaming) {
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_stream_sink_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &stream_ctx);
        } else {
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_sink_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &non_stream_body);
        }

        CURLcode code = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

        curl_slist_free_all(headers);

        if (code != CURLE_OK) {
            curl_easy_cleanup(curl);
            self->curl_handle = NULL;
            dyn_str_free(&stream_ctx.line_buf);
            dyn_str_free(&stream_ctx.accum_content);
            dyn_str_free(&stream_ctx.accum_reasoning);
            dyn_str_free(&stream_ctx.raw_fallback);
            dyn_str_free(&non_stream_body);

            for (size_t k = 0; k < stream_ctx.tool_call_count; k++) {
                if (stream_ctx.tool_calls[k].id) free(stream_ctx.tool_calls[k].id);
                if (stream_ctx.tool_calls[k].name) free(stream_ctx.tool_calls[k].name);
                if (stream_ctx.tool_calls[k].arguments_json) free(stream_ctx.tool_calls[k].arguments_json);
            }
            if (stream_ctx.tool_calls) free(stream_ctx.tool_calls);

            if (code == CURLE_COULDNT_CONNECT && (strstr(ep, "localhost") != NULL || strstr(ep, "127.0.0.1") != NULL)) {
                DynString err_ds = dyn_str_new();
                dyn_str_appendf(&err_ds, "Connection Error: Failed to connect to server at '%s'.", ep);
                res.content = err_ds.data;
                free(json_body);
                return res;
            }

            if (attempt < max_attempts - 1 && (code == CURLE_OPERATION_TIMEDOUT || code == CURLE_COULDNT_CONNECT)) {
                sleep(sleep_sec);
                sleep_sec *= 2;
                continue;
            }
            DynString err_ds = dyn_str_new();
            dyn_str_appendf(&err_ds, "Network Error: %s", curl_easy_strerror(code));
            res.content = err_ds.data;
            free(json_body);
            return res;
        }

        if ((http_code == 429 || http_code >= 500) && attempt < max_attempts - 1) {
            if (http_code == 429 && has_fallback) {
                dyn_str_free(&stream_ctx.line_buf);
                dyn_str_free(&stream_ctx.accum_content);
                dyn_str_free(&stream_ctx.accum_reasoning);
                dyn_str_free(&stream_ctx.raw_fallback);
                dyn_str_free(&non_stream_body);
                for (size_t k = 0; k < stream_ctx.tool_call_count; k++) {
                    if (stream_ctx.tool_calls[k].id) free(stream_ctx.tool_calls[k].id);
                    if (stream_ctx.tool_calls[k].name) free(stream_ctx.tool_calls[k].name);
                    if (stream_ctx.tool_calls[k].arguments_json) free(stream_ctx.tool_calls[k].arguments_json);
                }
                if (stream_ctx.tool_calls) free(stream_ctx.tool_calls);
                DynString err_ds = dyn_str_new();
                dyn_str_appendf(&err_ds, "API Error (HTTP 429): Rate limit exceeded on endpoint '%s'.", ep);
                res.content = err_ds.data;
                free(json_body);
                return res;
            }
            /* 429 is a rate limit, not a hiccup: use the provider's own number
               when it sent one (capped so a hostile value cannot stall a turn),
               otherwise floor the backoff at 4s. */
            if (http_code == 429) {
                if (stream_ctx.retry_after_sec > 0) {
                    long ra = stream_ctx.retry_after_sec;
                    /* Cap so a silly value cannot stall a turn; overridable so
                       the cap itself is testable. */
                    long cap = 30;
                    const char *cap_env = getenv("BELYA_RETRY_AFTER_CAP");
                    if (cap_env && *cap_env) {
                        long v = strtol(cap_env, NULL, 10);
                        if (v > 0) cap = v;
                    }
                    if (ra > cap) ra = cap;
                    sleep((unsigned)ra);
                    sleep_sec = 1;      /* already waited; do not add more */
                } else if (sleep_sec < 4) {
                    sleep_sec = 4;
                }
            }
            dyn_str_free(&stream_ctx.line_buf);
            dyn_str_free(&stream_ctx.accum_content);
            dyn_str_free(&stream_ctx.accum_reasoning);
            dyn_str_free(&stream_ctx.raw_fallback);
            dyn_str_free(&non_stream_body);

            for (size_t k = 0; k < stream_ctx.tool_call_count; k++) {
                if (stream_ctx.tool_calls[k].id) free(stream_ctx.tool_calls[k].id);
                if (stream_ctx.tool_calls[k].name) free(stream_ctx.tool_calls[k].name);
                if (stream_ctx.tool_calls[k].arguments_json) free(stream_ctx.tool_calls[k].arguments_json);
            }
            if (stream_ctx.tool_calls) free(stream_ctx.tool_calls);

            sleep(sleep_sec);
            sleep_sec *= 2;
            continue;
        }

        // Process Streaming Output
        if (self->streaming) {
            // Process any leftover trailing line
            if (stream_ctx.line_buf.len > 0) {
                stream_process_line(&stream_ctx, stream_ctx.line_buf.data);
            }
            dyn_str_free(&stream_ctx.line_buf);

            // Ensure non-null name and args on tool calls
            for (size_t k = 0; k < stream_ctx.tool_call_count; k++) {
                if (!stream_ctx.tool_calls[k].name) stream_ctx.tool_calls[k].name = xstrdup("");
                if (!stream_ctx.tool_calls[k].arguments_json) stream_ctx.tool_calls[k].arguments_json = xstrdup("{}");
            }

            res.content = stream_ctx.accum_content.len > 0 ? stream_ctx.accum_content.data : NULL;
            res.reasoning_content = stream_ctx.accum_reasoning.len > 0 ? stream_ctx.accum_reasoning.data : NULL;
            res.tool_calls = stream_ctx.tool_calls;
            res.tool_call_count = stream_ctx.tool_call_count;
            res.has_tool_call = stream_ctx.has_tool_call;
            res.prompt_tokens = stream_ctx.prompt_tokens;
            res.completion_tokens = stream_ctx.completion_tokens;
            res.cached_tokens = stream_ctx.cached_tokens;

            if (!res.content && !res.has_tool_call) {
                if (res.reasoning_content && strlen(res.reasoning_content) > 0) {
                    res.content = xstrdup(res.reasoning_content);
                } else {
                    // If stream was empty, check if raw_fallback was an error json
                    JsonValue *err_root = json_parse(stream_ctx.raw_fallback.data);
                    if (err_root) {
                        JsonValue *err_obj = json_obj_get(err_root, "error");
                        if (err_obj) {
                            const char *m = json_obj_get_str(err_obj, "message");
                            DynString err_ds = dyn_str_new();
                            dyn_str_appendf(&err_ds, "API Error (HTTP %ld): %s", http_code, m ? m : "Unknown error");
                            res.content = err_ds.data;
                        }
                        json_free(err_root);
                    }
                    if (!res.content) {
                        DynString empty_ds = dyn_str_new();
                        dyn_str_appendf(&empty_ds, "Empty response from stream (HTTP %ld).", http_code);
                        res.content = empty_ds.data;
                    }
                }
            }
            dyn_str_free(&stream_ctx.raw_fallback);
            free(json_body);
            return res;
        }

        // Non-streaming processing
        JsonValue *root = json_parse(non_stream_body.data);
        dyn_str_free(&non_stream_body);
        if (!root) {
            res.content = xstrdup("Error: Failed to parse upstream model JSON response.");
            free(json_body);
            return res;
        }

        JsonValue *err_obj = json_obj_get(root, "error");
        if (err_obj) {
            const char *err_msg = json_obj_get_str(err_obj, "message");
            DynString err_ds = dyn_str_new();
            dyn_str_appendf(&err_ds, "API Error (HTTP %ld): %s", http_code, err_msg ? err_msg : "Unknown error");
            res.content = err_ds.data;
            json_free(root);
            free(json_body);
            return res;
        }

        JsonValue *usage = json_obj_get(root, "usage");
        if (usage) {
            res.prompt_tokens = (size_t)json_obj_get_num(usage, "prompt_tokens", 0);
            res.completion_tokens = (size_t)json_obj_get_num(usage, "completion_tokens", 0);
            JsonValue *ptd = json_obj_get(usage, "prompt_tokens_details");
            if (ptd) {
                res.cached_tokens = (size_t)json_obj_get_num(ptd, "cached_tokens", 0);
            }
        }

        JsonValue *choices = json_obj_get(root, "choices");
        if (choices && choices->type == JSON_ARRAY && choices->u.array.count > 0) {
            JsonValue *choice = choices->u.array.items[0];
            JsonValue *message = json_obj_get(choice, "message");
            if (message) {
                const char *content_str = json_obj_get_str(message, "content");
                if (content_str && strlen(content_str) > 0) res.content = xstrdup(content_str);

                const char *reasoning = json_obj_get_str(message, "reasoning_content");
                if (!reasoning) reasoning = json_obj_get_str(message, "thinking");
                if (!reasoning) reasoning = json_obj_get_str(message, "reasoning");
                if (reasoning && strlen(reasoning) > 0) {
                    res.reasoning_content = xstrdup(reasoning);
                }

                JsonValue *tc_arr = json_obj_get(message, "tool_calls");
                if (tc_arr && tc_arr->type == JSON_ARRAY && tc_arr->u.array.count > 0) {
                    res.has_tool_call = true;
                    res.tool_call_count = tc_arr->u.array.count;
                    res.tool_calls = calloc(res.tool_call_count, sizeof(ModelParsedToolCall));
                    if (!res.tool_calls) {
                        res.tool_call_count = 0;
                        res.has_tool_call = false;
                    } else {
                        for (size_t i = 0; i < res.tool_call_count; i++) {
                            JsonValue *tc_item = tc_arr->u.array.items[i];
                            const char *t_id = json_obj_get_str(tc_item, "id");
                            JsonValue *fn = json_obj_get(tc_item, "function");
                            const char *f_name = fn ? json_obj_get_str(fn, "name") : "unknown";
                            const char *f_args = fn ? json_obj_get_str(fn, "arguments") : "{}";

                            res.tool_calls[i].id = xstrdup(t_id ? t_id : "call_default");
                            res.tool_calls[i].name = xstrdup(f_name ? f_name : "");
                            res.tool_calls[i].arguments_json = xstrdup(f_args ? f_args : "{}");
                        }
                    }
                }
            }
        }

        if ((!res.content || strlen(res.content) == 0) && !res.has_tool_call) {
            if (res.reasoning_content && strlen(res.reasoning_content) > 0) {
                if (res.content) free(res.content);
                res.content = xstrdup(res.reasoning_content);
            } else {
                if (res.content) free(res.content);
                DynString empty_ds = dyn_str_new();
                dyn_str_appendf(&empty_ds, "Empty model response (HTTP %ld).", http_code);
                res.content = empty_ds.data;
            }
        }

        json_free(root);
        free(json_body);
        return res;
    }

    free(json_body);
    res.content = xstrdup("Error: Maximum retry attempts exceeded.");
    return res;
}

static bool gateway_response_is_hard_failure(const ModelGatewayResponse *r) {
    if (!r) return true;
    if (r->has_tool_call) return false;
    if (!r->content || r->content[0] == '\0') return true;
    return strncmp(r->content, "Error:", 6) == 0 ||
           strncmp(r->content, "API Error", 9) == 0 ||
           strncmp(r->content, "Network Error", 13) == 0 ||
           strncmp(r->content, "Connection Error", 16) == 0 ||
           strncmp(r->content, "System Error", 12) == 0 ||
           strncmp(r->content, "Empty model response", 20) == 0 ||
           strncmp(r->content, "Empty response from stream", 26) == 0;
}

static ModelGatewayResponse openai_chat_complete(ModelGateway *self, const JsonValue *messages_json, const JsonValue *tools_schema) {
    if (!self) {
        ModelGatewayResponse r = {0};
        r.content = xstrdup("Error: gateway not initialized.");
        return r;
    }

    time_t now = time(NULL);

    bool has_fb = (self->fallback_endpoint && strlen(self->fallback_endpoint) > 0 &&
                   self->fallback_api_key && strlen(self->fallback_api_key) > 0);
    bool same_fb = (has_fb && self->endpoint && strcmp(self->endpoint, self->fallback_endpoint) == 0 &&
                    self->model && self->fallback_model && strcmp(self->model, self->fallback_model) == 0);
    if (same_fb) has_fb = false;

    bool has_loc = (self->local_endpoint && strlen(self->local_endpoint) > 0);
    bool same_loc = (has_loc && self->endpoint && strcmp(self->endpoint, self->local_endpoint) == 0);
    if (same_loc) has_loc = false;

    bool primary_circuit_open = (self->primary_breaker_tripped_until > now);
    bool try_primary = (self->endpoint && strlen(self->endpoint) > 0 && !primary_circuit_open);

    ModelGatewayResponse res = {0};
    bool primary_attempted = false;

    if (try_primary) {
        primary_attempted = true;
        res = openai_chat_complete_inner(self, messages_json, tools_schema,
                                         self->endpoint, self->api_key, self->model,
                                         has_fb || has_loc);
        if (!gateway_response_is_hard_failure(&res)) {
            self->primary_consecutive_failures = 0;
            self->primary_breaker_tripped_until = 0;
            return res;
        }

        self->primary_consecutive_failures++;
        bool is_429 = (res.content && strstr(res.content, "HTTP 429") != NULL);
        if (is_429 || self->primary_consecutive_failures >= 2) {
            self->primary_breaker_tripped_until = now + 60;
            fprintf(stderr, "[1;31m[ModelGateway CircuitBreaker]: Primary endpoint '%s' tripped breaker for 60s (failures=%d, 429=%d)[0m\n",
                    self->endpoint ? self->endpoint : "unknown",
                    self->primary_consecutive_failures, is_429 ? 1 : 0);
        }
    } else if (primary_circuit_open) {
        fprintf(stderr, "[1;33m[ModelGateway CircuitBreaker]: Primary endpoint breaker OPEN (cooling down for %ld more s). Routing to fallback ladder.[0m\n",
                (long)(self->primary_breaker_tripped_until - now));
    }

    // Tier 2: Fallback (e.g. OpenRouter)
    if (has_fb) {
        bool fb_circuit_open = (self->fallback_breaker_tripped_until > now);
        if (!fb_circuit_open || !try_primary) {
            if (primary_attempted) {
                char *primary_err = res.content ? xstrdup(res.content) : xstrdup("Unknown error");
                fprintf(stderr, "[1;33m[ModelGateway Failover]: Tier 1 Primary '%s' (%s) failed [%s]. Switching to Tier 2 Fallback '%s' (%s)...[0m\n",
                        self->endpoint ? self->endpoint : "unknown",
                        self->model ? self->model : "",
                        primary_err,
                        self->fallback_endpoint,
                        self->fallback_model ? self->fallback_model : "");
                free(primary_err);
                model_gateway_response_free(&res);
            }

            res = openai_chat_complete_inner(self, messages_json, tools_schema,
                                             self->fallback_endpoint, self->fallback_api_key, self->fallback_model,
                                             has_loc);
            if (!gateway_response_is_hard_failure(&res)) {
                self->fallback_consecutive_failures = 0;
                self->fallback_breaker_tripped_until = 0;
                return res;
            }

            self->fallback_consecutive_failures++;
            if (self->fallback_consecutive_failures >= 2) {
                self->fallback_breaker_tripped_until = now + 60;
            }
        }
    }

    // Tier 3: Local / Emergency Airgap
    if (has_loc) {
        char *prev_err = res.content ? xstrdup(res.content) : xstrdup("Unknown error");
        fprintf(stderr, "[1;35m[ModelGateway Failover]: Higher tiers failed [%s]. Switching to Tier 3 Local/Airgap '%s' (%s)...[0m\n",
                prev_err,
                self->local_endpoint,
                self->local_model ? self->local_model : "");
        free(prev_err);
        model_gateway_response_free(&res);

        res = openai_chat_complete_inner(self, messages_json, tools_schema,
                                         self->local_endpoint, self->local_api_key, self->local_model,
                                         false);
        if (!gateway_response_is_hard_failure(&res)) {
            return res;
        }
    }

    return res;
}

static bool is_known_tool(const char *name, const char *const *known, size_t count) {
    if (!name || strlen(name) == 0) return false;
    if (!known || count == 0) return true;
    for (size_t i = 0; i < count; i++) {
        if (known[i] && strcmp(known[i], name) == 0) return true;
    }
    return false;
}

static void try_add_scavenged_call(const char *json_str, const char *const *known_tools, size_t known_count,
                                   ModelParsedToolCall **out_calls, size_t *count, size_t *cap) {
    if (!json_str) return;
    JsonValue *root = json_parse(json_str);
    if (!root) return;

    if (root->type == JSON_OBJECT) {
        const char *tname = json_obj_get_str(root, "name");
        if (!tname) tname = json_obj_get_str(root, "tool");
        if (!tname) tname = json_obj_get_str(root, "action");
        bool self_args = false;
        if (!tname) {
            if (json_obj_get_str(root, "command")) {
                tname = "bash";
                self_args = true;
            } else if (json_obj_get_str(root, "new_text") && json_obj_get_str(root, "path")) {
                tname = "edit_file";
                self_args = true;
            } else if (json_obj_get_str(root, "content") && json_obj_get_str(root, "path")) {
                tname = "write_file";
                self_args = true;
            } else if (json_obj_get_str(root, "pattern")) {
                tname = "search_files";
                self_args = true;
            }
        }

        if (tname && is_known_tool(tname, known_tools, known_count)) {
            JsonValue *args_val = NULL;
            if (self_args) {
                args_val = root;
            } else {
                args_val = json_obj_get(root, "arguments");
                if (!args_val) args_val = json_obj_get(root, "parameters");
                if (!args_val) args_val = json_obj_get(root, "args");
                if (!args_val) args_val = json_obj_get(root, "action_input");
                if (!args_val) args_val = root; // fallback to root object
            }

            char *args_json = NULL;
            if (args_val) {
                if (args_val->type == JSON_STRING) {
                    args_json = xstrdup(args_val->u.string);
                } else {
                    args_json = json_serialize(args_val);
                }
            } else {
                args_json = xstrdup("{}");
            }

            if (*count >= *cap) {
                size_t new_cap = (*cap == 0) ? 4 : (*cap * 2);
                void *tmp = realloc(*out_calls, sizeof(ModelParsedToolCall) * new_cap);
                if (!tmp) {
                    fprintf(stderr, "[Fatal] Out of memory in try_add_scavenged_call\n");
                    abort();
                }
                *out_calls = tmp;
                *cap = new_cap;
            }

            char id_buf[64];
            snprintf(id_buf, sizeof(id_buf), "scavenged_%zu", *count + 1);
            (*out_calls)[*count].id = xstrdup(id_buf);
            (*out_calls)[*count].name = xstrdup(tname);
            (*out_calls)[*count].arguments_json = args_json ? args_json : xstrdup("{}");
            (*count)++;
        }
    }
    json_free(root);
}

static void scavenge_dsml_tool_calls(const char *src, const char *const *known_tools, size_t known_count,
                                     ModelParsedToolCall **out_calls, size_t *count, size_t *cap) {
    if (!src) return;
    const char *p = src;
    while ((p = strstr(p, "invoke name=\"")) != NULL) {
        const char *name_start = p + strlen("invoke name=\"");
        const char *name_end = strchr(name_start, '"');
        if (!name_end) break;
        size_t nlen = (size_t)(name_end - name_start);
        char tname[64] = {0};
        if (nlen < sizeof(tname)) {
            memcpy(tname, name_start, nlen);
            tname[nlen] = '\0';
        }

        const char *inv_end = strstr(name_end, "invoke>");
        if (!inv_end) break;

        JsonValue *args_obj = json_create_object();
        const char *param_p = name_end;
        while ((param_p = strstr(param_p, "parameter name=\"")) != NULL && param_p < inv_end) {
            const char *pk_start = param_p + strlen("parameter name=\"");
            const char *pk_end = strchr(pk_start, '"');
            if (!pk_end || pk_end > inv_end) break;
            size_t pk_len = (size_t)(pk_end - pk_start);
            char pkey[64] = {0};
            if (pk_len < sizeof(pkey)) {
                memcpy(pkey, pk_start, pk_len);
                pkey[pk_len] = '\0';
            }

            const char *val_start = strchr(pk_end, '>');
            if (!val_start || val_start > inv_end) break;
            val_start++;

            const char *val_end = strstr(val_start, "parameter>");
            if (!val_end || val_end > inv_end) break;
            const char *real_val_end = val_end;
            while (real_val_end > val_start && *(real_val_end - 1) != '<') {
                real_val_end--;
            }
            if (real_val_end > val_start && *(real_val_end - 1) == '<') {
                real_val_end--;
            }

            size_t val_len = (size_t)(real_val_end - val_start);
            char *val_str = malloc(val_len + 1);
            if (val_str) {
                memcpy(val_str, val_start, val_len);
                val_str[val_len] = '\0';
                json_obj_add(args_obj, pkey, json_create_string(val_str));
                free(val_str);
            }

            param_p = val_end + strlen("parameter>");
        }

        if (is_known_tool(tname, known_tools, known_count)) {
            char *args_json = json_serialize(args_obj);
            if (*count >= *cap) {
                size_t new_cap = (*cap == 0) ? 4 : (*cap * 2);
                void *tmp = realloc(*out_calls, sizeof(ModelParsedToolCall) * new_cap);
                if (!tmp) {
                    fprintf(stderr, "[Fatal] Out of memory in scavenge_dsml_tool_calls\n");
                    abort();
                }
                *out_calls = tmp;
                *cap = new_cap;
            }
            char id_buf[64];
            snprintf(id_buf, sizeof(id_buf), "dsml_%zu", *count + 1);
            (*out_calls)[*count].id = xstrdup(id_buf);
            (*out_calls)[*count].name = xstrdup(tname);
            (*out_calls)[*count].arguments_json = args_json ? args_json : xstrdup("{}");
            (*count)++;
        }
        json_free(args_obj);
        p = inv_end + strlen("invoke>");
    }
}

size_t model_gateway_scavenge_tool_calls(const char *content, const char *reasoning,
                                         const char *const *known_tool_names, size_t known_count,
                                         ModelParsedToolCall **out_calls) {
    if (!out_calls) return 0;
    *out_calls = NULL;
    size_t count = 0;
    size_t cap = 0;

    const char *sources[2] = {reasoning, content};
    for (int s = 0; s < 2; s++) {
        const char *src = sources[s];
        if (!src || strlen(src) == 0) continue;
        size_t initial_count = count;

        // 0. Check for DSML XML tool calls (<｜DSML｜invoke... or <invoke...)
        scavenge_dsml_tool_calls(src, known_tool_names, known_count, out_calls, &count, &cap);

        // 1. Check for <tool_call> ... </tool_call> tags
        const char *p = src;
        while ((p = strstr(p, "<tool_call>")) != NULL) {
            p += strlen("<tool_call>");
            const char *end_tag = strstr(p, "</tool_call>");
            if (!end_tag) break;
            size_t tag_len = (size_t)(end_tag - p);
            char *sub = malloc(tag_len + 1);
            if (sub) {
                memcpy(sub, p, tag_len);
                sub[tag_len] = '\0';

                size_t offset = 0;
                char *json_obj_str = extract_json_object(sub, &offset);
                if (json_obj_str) {
                    try_add_scavenged_call(json_obj_str, known_tool_names, known_count, out_calls, &count, &cap);
                    free(json_obj_str);
                } else {
                    try_add_scavenged_call(sub, known_tool_names, known_count, out_calls, &count, &cap);
                }
                free(sub);
            }
            p = end_tag + strlen("</tool_call>");
        }

        // 2. If no <tool_call> tags were found in this source, scan for raw JSON objects
        if (count == initial_count) {
            p = src;
            while ((p = strchr(p, '{')) != NULL) {
                size_t next_off = 0;
                char *json_obj_str = extract_json_object(p, &next_off);
                if (json_obj_str && next_off > 0) {
                    size_t prev_count = count;
                    try_add_scavenged_call(json_obj_str, known_tool_names, known_count, out_calls, &count, &cap);
                    free(json_obj_str);
                    if (count > prev_count) {
                        p += next_off;
                        continue;
                    }
                }
                p++;
            }
        }

        // 3. Fallback: Check for markdown codeblocks (e.g. ```bash ... ``` or ```sh ... ```) if no tool call was scavenged
        if (count == initial_count && is_known_tool("bash", known_tool_names, known_count)) {
            const char *cb = src;
            while ((cb = strstr(cb, "```")) != NULL) {
                cb += 3;
                bool is_sh = false;
                if (strncmp(cb, "bash\n", 5) == 0 || strncmp(cb, "bash\r\n", 6) == 0) {
                    cb = strchr(cb, '\n');
                    if (cb) cb++;
                    is_sh = true;
                } else if (strncmp(cb, "sh\n", 3) == 0 || strncmp(cb, "sh\r\n", 4) == 0) {
                    cb = strchr(cb, '\n');
                    if (cb) cb++;
                    is_sh = true;
                }
                if (is_sh && cb) {
                    const char *cb_end = strstr(cb, "```");
                    if (cb_end && cb_end > cb) {
                        size_t cmd_len = (size_t)(cb_end - cb);
                        while (cmd_len > 0 && (cb[cmd_len - 1] == ' ' || cb[cmd_len - 1] == '\t' || cb[cmd_len - 1] == '\r' || cb[cmd_len - 1] == '\n')) {
                            cmd_len--;
                        }
                        if (cmd_len > 0) {
                            char *cmd = malloc(cmd_len + 1);
                            if (cmd) {
                                memcpy(cmd, cb, cmd_len);
                                cmd[cmd_len] = '\0';

                                JsonValue *bargs = json_create_object();
                                json_obj_add(bargs, "command", json_create_string(cmd));
                                char *bargs_json = json_serialize(bargs);
                                json_free(bargs);
                                free(cmd);

                                if (count >= cap) {
                                    size_t new_cap = (cap == 0) ? 4 : (cap * 2);
                                    void *tmp = realloc(*out_calls, sizeof(ModelParsedToolCall) * new_cap);
                                    if (!tmp) {
                                        free(bargs_json);
                                        break;
                                    }
                                    *out_calls = tmp;
                                    cap = new_cap;
                                }
                                char id_buf[64];
                                snprintf(id_buf, sizeof(id_buf), "codeblock_%zu", count + 1);
                                (*out_calls)[count].id = xstrdup(id_buf);
                                (*out_calls)[count].name = xstrdup("bash");
                                (*out_calls)[count].arguments_json = bargs_json ? bargs_json : xstrdup("{\"command\":\"\"}");
                                count++;
                            }
                        }
                        cb = cb_end + 3;
                        continue;
                    }
                }
            }
        }
    }

    return count;
}

ModelProtocolMode model_gateway_detect_protocol(const char *endpoint, const char *model) {
    if (endpoint && strstr(endpoint, "api.anthropic.com") != NULL) {
        return PROTOCOL_ANTHROPIC;
    }
    if (model) {
        if (strstr(model, "claude") != NULL) {
            return PROTOCOL_ANTHROPIC;
        }
        if (strstr(model, "hermes") != NULL) {
            return PROTOCOL_HERMES;
        }
        if (strstr(model, "deepseek") != NULL || strstr(model, "r1") != NULL) {
            return PROTOCOL_DEEPSEEK;
        }
    }
    return PROTOCOL_OPENAI;
}

void model_gateway_set_protocol(ModelGateway *gw, ModelProtocolMode protocol) {
    if (gw) gw->protocol = protocol;
}

void model_gateway_set_thinking_budget(ModelGateway *gw, int budget_tokens) {
    if (gw) gw->thinking_budget_tokens = budget_tokens;
}

ModelGateway *model_gateway_init(const char *endpoint, const char *api_key, const char *model) {
    if (!endpoint) return NULL;
    ModelGateway *gw = calloc(1, sizeof(ModelGateway));
    if (!gw) return NULL;
    gw->endpoint = xstrdup(endpoint);
    gw->api_key = secrets_strdup_secure(api_key ? api_key : "", NULL);
    gw->model = xstrdup(model ? model : "hermes-3");
    const char *ua_env = getenv("MODEL_USER_AGENT");
    gw->user_agent = xstrdup(ua_env && strlen(ua_env) > 0 ? ua_env : "BelyaAgent/4.0 (Autonomous C99 Engine)");
    if (!gw->endpoint || !gw->api_key || !gw->model || !gw->user_agent) {
        if (gw->endpoint) free(gw->endpoint);
        if (gw->api_key) secrets_free(gw->api_key);
        if (gw->model) free(gw->model);
        if (gw->user_agent) free(gw->user_agent);
        free(gw);
        return NULL;
    }
    gw->timeout_sec = 120;
    gw->max_retries = 3;
    gw->streaming = true;
    gw->protocol = model_gateway_detect_protocol(gw->endpoint, gw->model);
    const char *tb_env = getenv("MODEL_THINKING_BUDGET");
    if (tb_env && atoi(tb_env) > 0) {
        gw->thinking_budget_tokens = atoi(tb_env);
    }
    const char *pc_env = getenv("PROMPT_CACHING");
    if (pc_env && (strcmp(pc_env, "true") == 0 || strcmp(pc_env, "1") == 0)) {
        gw->prompt_caching = true;
    }
    gw->chat_complete = openai_chat_complete;

    // Auto-detect fallback provider if configured (e.g. OpenRouter failover)
    const char *fb_ep = getenv("FALLBACK_MODEL_ENDPOINT");
    const char *fb_key = getenv("FALLBACK_MODEL_API_KEY");
    if (!fb_key || strlen(fb_key) == 0) fb_key = getenv("OPENROUTER_API_KEY");
    const char *fb_mod = getenv("FALLBACK_MODEL_NAME");
    if (!fb_mod || strlen(fb_mod) == 0) fb_mod = getenv("OPENROUTER_MODEL");
    if ((!fb_mod || strlen(fb_mod) == 0) && fb_key && strlen(fb_key) > 0) fb_mod = "deepseek/deepseek-v4-flash";
    if ((!fb_ep || strlen(fb_ep) == 0) && fb_key && strlen(fb_key) > 0) fb_ep = "https://openrouter.ai/api/v1/chat/completions";

    if (fb_ep && fb_key && strlen(fb_key) > 0) {
        model_gateway_set_fallback(gw, fb_ep, fb_key, fb_mod);
    }

    // Auto-detect local/airgap provider if configured (Tier 3)
    const char *loc_ep = getenv("LOCAL_MODEL_ENDPOINT");
    if (!loc_ep || strlen(loc_ep) == 0) loc_ep = getenv("MODEL_LOCAL_ENDPOINT");
    const char *loc_key = getenv("LOCAL_MODEL_API_KEY");
    const char *loc_mod = getenv("LOCAL_MODEL_NAME");
    if (!loc_mod || strlen(loc_mod) == 0) loc_mod = "qwen2.5-coder:7b";
    if (loc_ep && strlen(loc_ep) > 0) {
        model_gateway_set_local(gw, loc_ep, loc_key ? loc_key : "none", loc_mod);
    }

    return gw;
}

void model_gateway_set_fallback(ModelGateway *gw, const char *endpoint, const char *api_key, const char *model) {
    if (!gw) return;
    if (gw->fallback_endpoint) { free(gw->fallback_endpoint); gw->fallback_endpoint = NULL; }
    if (gw->fallback_api_key) { secrets_free(gw->fallback_api_key); gw->fallback_api_key = NULL; }
    if (gw->fallback_model) { free(gw->fallback_model); gw->fallback_model = NULL; }
    if (endpoint && strlen(endpoint) > 0) gw->fallback_endpoint = xstrdup(endpoint);
    if (api_key && strlen(api_key) > 0) gw->fallback_api_key = secrets_strdup_secure(api_key, NULL);
    if (model && strlen(model) > 0) gw->fallback_model = xstrdup(model);
}

void model_gateway_set_local(ModelGateway *gw, const char *endpoint, const char *api_key, const char *model) {
    if (!gw) return;
    if (gw->local_endpoint) { free(gw->local_endpoint); gw->local_endpoint = NULL; }
    if (gw->local_api_key) { secrets_free(gw->local_api_key); gw->local_api_key = NULL; }
    if (gw->local_model) { free(gw->local_model); gw->local_model = NULL; }
    if (endpoint && strlen(endpoint) > 0) gw->local_endpoint = xstrdup(endpoint);
    if (api_key && strlen(api_key) > 0) gw->local_api_key = secrets_strdup_secure(api_key, NULL);
    if (model && strlen(model) > 0) gw->local_model = xstrdup(model);
}

void model_gateway_free(ModelGateway *gw) {
    if (!gw) return;
    if (gw->curl_handle) {
        curl_easy_cleanup((CURL *)gw->curl_handle);
        gw->curl_handle = NULL;
    }
    free(gw->endpoint);
    secrets_free(gw->api_key);
    free(gw->model);
    free(gw->user_agent);
    if (gw->fallback_endpoint) free(gw->fallback_endpoint);
    if (gw->fallback_api_key) secrets_free(gw->fallback_api_key);
    if (gw->fallback_model) free(gw->fallback_model);
    if (gw->local_endpoint) free(gw->local_endpoint);
    if (gw->local_api_key) secrets_free(gw->local_api_key);
    if (gw->local_model) free(gw->local_model);
    free(gw);
}

void model_gateway_response_free(ModelGatewayResponse *resp) {
    if (!resp) return;
    if (resp->content) free(resp->content);
    if (resp->reasoning_content) free(resp->reasoning_content);
    for (size_t i = 0; i < resp->tool_call_count; i++) {
        if (resp->tool_calls[i].id) free(resp->tool_calls[i].id);
        if (resp->tool_calls[i].name) free(resp->tool_calls[i].name);
        if (resp->tool_calls[i].arguments_json) free(resp->tool_calls[i].arguments_json);
    }
    if (resp->tool_calls) free(resp->tool_calls);
    memset(resp, 0, sizeof(ModelGatewayResponse));
}

static GatewayEndpointProbe probe_single_endpoint(const char *ep, const char *key, const char *mod, const char *user_agent) {
    GatewayEndpointProbe p;
    memset(&p, 0, sizeof(GatewayEndpointProbe));
    if (!ep || strlen(ep) == 0) {
        p.details = xstrdup("Endpoint not configured");
        return p;
    }

    p.endpoint = xstrdup(ep);
    p.model = mod ? xstrdup(mod) : xstrdup("default");

    char target_url[1024];
    bool is_openrouter = (strstr(ep, "openrouter.ai") != NULL);
    bool is_ollama = (strstr(ep, "11434") != NULL || strstr(ep, "localhost") != NULL || strstr(ep, "127.0.0.1") != NULL);
    bool is_anthropic = (strstr(ep, "anthropic.com") != NULL);
    bool is_vllm = (strstr(ep, ":8000") != NULL);
    bool is_falcon = (mod && (strstr(mod, "falcon") != NULL || strstr(mod, "Falcon") != NULL));

    if (is_openrouter) {
        p.provider = xstrdup("OpenRouter");
        snprintf(target_url, sizeof(target_url), "https://openrouter.ai/api/v1/auth/key");
    } else if (is_ollama) {
        p.provider = xstrdup(is_falcon ? "UAE TII Falcon (Local Ollama)" : "Local Ollama");
        const char *slash = strstr(ep, "://");
        const char *host_start = slash ? slash + 3 : ep;
        const char *path_start = strchr(host_start, '/');
        if (path_start) {
            size_t host_len = (size_t)(path_start - ep);
            snprintf(target_url, sizeof(target_url), "%.*s/api/tags", (int)host_len, ep);
        } else {
            snprintf(target_url, sizeof(target_url), "%s/api/tags", ep);
        }
    } else if (is_anthropic) {
        p.provider = xstrdup("Anthropic");
        snprintf(target_url, sizeof(target_url), "https://api.anthropic.com/v1/models");
    } else if (is_vllm) {
        p.provider = xstrdup(is_falcon ? "UAE TII Falcon (Local vLLM)" : "Local vLLM");
        const char *cc = strstr(ep, "/chat/completions");
        if (cc) {
            size_t base_len = (size_t)(cc - ep);
            snprintf(target_url, sizeof(target_url), "%.*s/models", (int)base_len, ep);
        } else {
            snprintf(target_url, sizeof(target_url), "%s", ep);
        }
    } else {
        p.provider = xstrdup("OpenAI-Compatible");
        const char *cc = strstr(ep, "/chat/completions");
        if (cc) {
            size_t base_len = (size_t)(cc - ep);
            snprintf(target_url, sizeof(target_url), "%.*s/models", (int)base_len, ep);
        } else {
            snprintf(target_url, sizeof(target_url), "%s", ep);
        }
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        p.details = xstrdup("Failed to initialize libcurl");
        return p;
    }

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");

    if (key && strlen(key) > 0 && strcmp(key, "none") != 0 && strcmp(key, "ollama") != 0) {
        if (is_anthropic) {
            char hdr[512];
            snprintf(hdr, sizeof(hdr), "x-api-key: %s", key);
            headers = curl_slist_append(headers, hdr);
            headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
        } else {
            char hdr[512];
            snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s", key);
            headers = curl_slist_append(headers, hdr);
        }
    }

    if (is_openrouter) {
        headers = curl_slist_append(headers, "HTTP-Referer: https://github.com/M4F-S/Belya");
        headers = curl_slist_append(headers, "X-Title: Belya Agent Preflight");
    }

    DynString resp_body = dyn_str_new();

    curl_easy_setopt(curl, CURLOPT_URL, target_url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_sink_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent ? user_agent : "BelyaAgent/4.0 Preflight-Probe");

    CURLcode code = curl_easy_perform(curl);
    double total_time = 0.0;
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &total_time);
    p.latency_ms = total_time * 1000.0;

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    p.http_code = http_code;

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    DynString ds = dyn_str_new();

    if (code == CURLE_COULDNT_CONNECT) {
        p.reachable = false;
        p.auth_valid = false;
        if (is_ollama) {
            dyn_str_append(&ds, "Ollama daemon offline (Connection refused). Start with 'ollama serve'.");
        } else {
            dyn_str_append(&ds, "Server unreachable (Connection refused).");
        }
    } else if (code == CURLE_OPERATION_TIMEDOUT) {
        p.reachable = false;
        p.auth_valid = false;
        dyn_str_append(&ds, "Connection timed out (>5000ms).");
    } else if (code != CURLE_OK) {
        p.reachable = false;
        p.auth_valid = false;
        dyn_str_appendf(&ds, "Curl transport error: %s", curl_easy_strerror(code));
    } else {
        p.reachable = true;
        if (http_code == 200) {
            p.auth_valid = true;
            if (is_openrouter) {
                JsonValue *root = json_parse(resp_body.data);
                if (root) {
                    JsonValue *data = json_obj_get(root, "data");
                    if (data) {
                        double usage = json_obj_get_num(data, "usage", -1.0);
                        bool is_free = json_obj_get_bool(data, "is_free_tier", false);
                        dyn_str_appendf(&ds, "Auth Verified. Account usage: $%.2f%s",
                                        usage >= 0 ? usage : 0.0, is_free ? " (Free Tier)" : "");
                    } else {
                        dyn_str_append(&ds, "Auth Verified (HTTP 200 OK).");
                    }
                    json_free(root);
                } else {
                    dyn_str_append(&ds, "Auth Verified (HTTP 200 OK).");
                }
            } else if (is_ollama) {
                JsonValue *root = json_parse(resp_body.data);
                bool model_found = false;
                if (root) {
                    JsonValue *models = json_obj_get(root, "models");
                    if (models && models->type == JSON_ARRAY) {
                        for (size_t mi = 0; mi < models->u.array.count; mi++) {
                            JsonValue *m_item = models->u.array.items[mi];
                            const char *m_name = json_obj_get_str(m_item, "name");
                            const char *m_model = json_obj_get_str(m_item, "model");
                            if ((m_name && mod && (strcmp(m_name, mod) == 0 || strstr(m_name, mod) != NULL)) ||
                                (m_model && mod && (strcmp(m_model, mod) == 0 || strstr(m_model, mod) != NULL))) {
                                model_found = true;
                                break;
                            }
                        }
                    }
                    json_free(root);
                }
                if (model_found) {
                    dyn_str_appendf(&ds, "Online & Verified. Model '%s' confirmed loaded.", mod ? mod : "");
                } else {
                    dyn_str_appendf(&ds, "Online, but model '%s' not listed in 'ollama list' (run 'ollama pull %s').",
                                    mod ? mod : "", mod ? mod : "");
                }
            } else if (is_vllm) {
                JsonValue *root = json_parse(resp_body.data);
                bool model_found = false;
                if (root) {
                    JsonValue *data = json_obj_get(root, "data");
                    if (data && data->type == JSON_ARRAY && mod) {
                        for (size_t di = 0; di < data->u.array.count; di++) {
                            JsonValue *d_item = data->u.array.items[di];
                            const char *d_id = json_obj_get_str(d_item, "id");
                            if (d_id && (strcmp(d_id, mod) == 0 || strstr(d_id, mod) != NULL || strstr(mod, d_id) != NULL)) {
                                model_found = true;
                                break;
                            }
                        }
                    }
                    json_free(root);
                }
                if (model_found) {
                    dyn_str_appendf(&ds, "Online & Verified. UAE Model '%s' confirmed loaded.", mod ? mod : "");
                } else {
                    dyn_str_appendf(&ds, "vLLM online (HTTP 200 OK). Target model: '%s'.", mod ? mod : "default");
                }
            } else {
                dyn_str_append(&ds, "Endpoint verified & authorized (HTTP 200 OK).");
            }
        } else if (http_code == 401 || http_code == 403) {
            p.auth_valid = false;
            char *err_msg = NULL;
            JsonValue *root = json_parse(resp_body.data);
            if (root) {
                JsonValue *err_obj = json_obj_get(root, "error");
                if (err_obj) {
                    const char *m = json_obj_get_str(err_obj, "message");
                    if (m) err_msg = xstrdup(m);
                }
                json_free(root);
            }
            dyn_str_appendf(&ds, "AUTHENTICATION FAILED (HTTP %ld): %s. Check API key!",
                            http_code, err_msg ? err_msg : "Invalid or expired key");
            if (err_msg) free(err_msg);
        } else if (http_code == 404) {
            p.auth_valid = true;
            dyn_str_append(&ds, "Endpoint online (HTTP 404 on probe path; completions endpoint active).");
        } else {
            dyn_str_appendf(&ds, "Gateway responded with HTTP %ld.", http_code);
        }
    }

    dyn_str_free(&resp_body);
    p.details = ds.data;
    return p;
}

ModelGatewayProbeResult model_gateway_preflight_probe(const ModelGateway *gw) {
    ModelGatewayProbeResult res;
    memset(&res, 0, sizeof(ModelGatewayProbeResult));
    if (!gw) return res;

    res.primary = probe_single_endpoint(gw->endpoint, gw->api_key, gw->model, gw->user_agent);

    if (gw->fallback_endpoint && strlen(gw->fallback_endpoint) > 0) {
        res.has_fallback = true;
        res.fallback = probe_single_endpoint(gw->fallback_endpoint, gw->fallback_api_key, gw->fallback_model, gw->user_agent);
    }

    if (gw->local_endpoint && strlen(gw->local_endpoint) > 0) {
        res.has_local = true;
        res.local = probe_single_endpoint(gw->local_endpoint, gw->local_api_key, gw->local_model, gw->user_agent);
    }

    res.all_ok = (res.primary.reachable && res.primary.auth_valid);
    if (!res.all_ok && res.has_fallback && res.fallback.reachable && res.fallback.auth_valid) {
        res.all_ok = true;
    }
    if (!res.all_ok && res.has_local && res.local.reachable && res.local.auth_valid) {
        res.all_ok = true;
    }

    return res;
}

void model_gateway_probe_result_free(ModelGatewayProbeResult *res) {
    if (!res) return;
    if (res->primary.endpoint) free(res->primary.endpoint);
    if (res->primary.model) free(res->primary.model);
    if (res->primary.provider) free(res->primary.provider);
    if (res->primary.details) free(res->primary.details);

    if (res->fallback.endpoint) free(res->fallback.endpoint);
    if (res->fallback.model) free(res->fallback.model);
    if (res->fallback.provider) free(res->fallback.provider);
    if (res->fallback.details) free(res->fallback.details);

    if (res->has_local) {
        if (res->local.endpoint) free(res->local.endpoint);
        if (res->local.model) free(res->local.model);
        if (res->local.provider) free(res->local.provider);
        if (res->local.details) free(res->local.details);
    }

    memset(res, 0, sizeof(ModelGatewayProbeResult));
}

void model_gateway_print_probe_report(const ModelGatewayProbeResult *res) {
    if (!res) return;
    printf("\n\033[1;36m======================= Gateway Pre-Flight Health Probe =======================\033[0m\n");

    const char *p_color = (res->primary.reachable && res->primary.auth_valid) ? "\033[1;32m" :
                          (res->primary.reachable ? "\033[1;31m" : "\033[1;33m");
    const char *p_tag = (res->primary.reachable && res->primary.auth_valid) ? "[HEALTHY]" :
                        (res->primary.reachable ? "[AUTH ERROR]" : "[OFFLINE]");

    printf("  \033[1;37mPrimary\033[0m  [%s]: %s (%s)\n",
           res->primary.provider ? res->primary.provider : "Unknown",
           res->primary.endpoint ? res->primary.endpoint : "None",
           res->primary.model ? res->primary.model : "default");
    printf("           -> %s%s\033[0m %s (%.0f ms)\n",
           p_color, p_tag,
           res->primary.details ? res->primary.details : "",
           res->primary.latency_ms);

    if (res->has_fallback) {
        const char *f_color = (res->fallback.reachable && res->fallback.auth_valid) ? "\033[1;32m" :
                              (res->fallback.reachable ? "\033[1;31m" : "\033[1;33m");
        const char *f_tag = (res->fallback.reachable && res->fallback.auth_valid) ? "[HEALTHY]" :
                            (res->fallback.reachable ? "[AUTH ERROR]" : "[OFFLINE]");

        printf("  \033[1;37mFallback\033[0m [%s]: %s (%s)\n",
               res->fallback.provider ? res->fallback.provider : "Unknown",
               res->fallback.endpoint ? res->fallback.endpoint : "None",
               res->fallback.model ? res->fallback.model : "default");
        printf("           -> %s%s\033[0m %s (%.0f ms)\n",
               f_color, f_tag,
               res->fallback.details ? res->fallback.details : "",
               res->fallback.latency_ms);
    } else {
        printf("  \033[1;37mFallback\033[0m: None configured (Single-point of failure)\n");
    }

    if (!res->all_ok) {
        printf("\033[1;31m  [CRITICAL ALERT] No functional upstream model available! Check your network and .env API keys.\033[0m\n");
    } else if (!res->primary.reachable && res->has_fallback && res->fallback.reachable) {
        printf("\033[1;33m  [NOTICE] Primary provider offline; transparent failover to %s is active.\033[0m\n",
               res->fallback.provider ? res->fallback.provider : "fallback");
    }
    printf("\033[1;36m==============================================================================\033[0m\n\n");
}

/* Championship & UAE Ecosystem Model Presets Implementation */
static const ModelPresetConfig g_model_presets[] = {
    {
        "falcon",
        "falcon3:7b",
        "http://localhost:11434/v1/chat/completions",
        "UAE TII Falcon-3 (7B Instruct - Sovereign UAE Model via Ollama)",
        true
    },
    {
        "falcon3",
        "falcon3:7b",
        "http://localhost:11434/v1/chat/completions",
        "UAE TII Falcon-3 (7B Instruct - Sovereign UAE Model via Ollama)",
        true
    },
    {
        "falcon-vllm",
        "tiiuae/Falcon3-7B-Instruct",
        "http://localhost:8000/v1/chat/completions",
        "UAE TII Falcon-3 (High-Throughput Local vLLM Inference Engine)",
        true
    },
    {
        "falcon2",
        "falcon2:11b",
        "http://localhost:11434/v1/chat/completions",
        "UAE TII Falcon-2 (11B Foundation Model - Local Ollama)",
        true
    },
    {
        "qwen",
        "qwen2.5-coder:7b",
        "http://localhost:11434/v1/chat/completions",
        "Qwen 2.5 Coder (7B Instruct - Local Air-Gapped Ollama)",
        true
    },
    {
        "deepseek",
        "deepseek-r1:8b",
        "http://localhost:11434/v1/chat/completions",
        "DeepSeek R1 (8B Distill - Local Ollama Reasoning Engine)",
        true
    },
    {
        "airgap",
        "falcon3:7b",
        "http://localhost:11434/v1/chat/completions",
        "Strict Air-Gapped Zero-Egress Local Mode (UAE TII Falcon-3 Sovereign)",
        true
    }
};
static const size_t g_model_presets_count = sizeof(g_model_presets) / sizeof(g_model_presets[0]);

const ModelPresetConfig *model_preset_get(const char *name) {
    if (!name || strlen(name) == 0) return NULL;
    for (size_t i = 0; i < g_model_presets_count; i++) {
        if (strcasecmp(g_model_presets[i].name, name) == 0) {
            return &g_model_presets[i];
        }
    }
    return NULL;
}

void model_presets_print_list(void) {
    printf("\n\033[1;36m====================== UAE & Championship Model Presets ======================\033[0m\n");
    printf("  \033[1;37m%-14s %-26s %-12s %s\033[0m\n", "PRESET", "MODEL", "TYPE", "DESCRIPTION");
    printf("  --------------------------------------------------------------------------------\n");
    for (size_t i = 0; i < g_model_presets_count; i++) {
        if (strcmp(g_model_presets[i].name, "falcon3") == 0) continue; // alias
        printf("  \033[1;32m%-14s\033[0m %-26s %-12s %s\n",
               g_model_presets[i].name,
               g_model_presets[i].model_name,
               g_model_presets[i].is_airgap ? "Air-Gapped" : "Cloud",
               g_model_presets[i].description);
    }
    printf("\033[1;36m==============================================================================\033[0m\n\n");
}

