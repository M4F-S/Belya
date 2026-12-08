#ifndef MODEL_ADAPTER_H
#define MODEL_ADAPTER_H

#include "common.h"
#include <time.h>
#include "minijson.h"

typedef struct {
    char *id;
    char *name;
    char *arguments_json;
} ModelParsedToolCall;

typedef struct {
    char *content;
    char *reasoning_content;
    ModelParsedToolCall *tool_calls;
    size_t tool_call_count;
    bool has_tool_call;
    size_t prompt_tokens;
    size_t completion_tokens;
    size_t cached_tokens;
} ModelGatewayResponse;

typedef void (*TokenStreamCallback)(const char *token, bool is_reasoning, void *userdata);

typedef enum {
    PROTOCOL_AUTO = 0,
    PROTOCOL_OPENAI,
    PROTOCOL_ANTHROPIC,
    PROTOCOL_HERMES,
    PROTOCOL_DEEPSEEK
} ModelProtocolMode;

typedef struct ModelGateway {
    char *endpoint;
    char *api_key;
    char *model;
    char *user_agent; // HTTP User-Agent sent on every gateway request
    char *fallback_endpoint;
    char *fallback_api_key;
    char *fallback_model;
    char *local_endpoint;
    char *local_api_key;
    char *local_model;
    time_t primary_breaker_tripped_until;
    int primary_consecutive_failures;
    time_t fallback_breaker_tripped_until;
    int fallback_consecutive_failures;
    int timeout_sec;
    int max_retries;
    bool streaming;
    bool prompt_caching;
    ModelProtocolMode protocol;
    int thinking_budget_tokens;
    TokenStreamCallback stream_cb;
    void *stream_userdata;
    void *curl_handle; // Persistent CURL handle for HTTP Keep-Alive
    ModelGatewayResponse (*chat_complete)(struct ModelGateway *self, const JsonValue *messages_json, const JsonValue *tools_schema);
} ModelGateway;

ModelGateway *model_gateway_init(const char *endpoint, const char *api_key, const char *model);
ModelProtocolMode model_gateway_detect_protocol(const char *endpoint, const char *model);
void model_gateway_set_protocol(ModelGateway *gw, ModelProtocolMode protocol);
void model_gateway_set_thinking_budget(ModelGateway *gw, int budget_tokens);
void model_gateway_set_fallback(ModelGateway *gw, const char *endpoint, const char *api_key, const char *model);
void model_gateway_set_local(ModelGateway *gw, const char *endpoint, const char *api_key, const char *model);
void model_gateway_free(ModelGateway *gw);
void model_gateway_response_free(ModelGatewayResponse *resp);

/* Exact JSON body for one chat-completion POST (shared with --dump-prompt). */
char *model_gateway_build_request_json(ModelGateway *self, const JsonValue *messages_json,
                                       const JsonValue *tools_schema, const char *mod, const char *ep);

size_t model_gateway_scavenge_tool_calls(const char *content, const char *reasoning,
                                         const char *const *known_tool_names, size_t known_count,
                                         ModelParsedToolCall **out_calls);

typedef struct {
    char *endpoint;
    char *model;
    char *provider;
    bool reachable;
    bool auth_valid;
    long http_code;
    double latency_ms;
    char *details;
} GatewayEndpointProbe;

typedef struct {
    GatewayEndpointProbe primary;
    GatewayEndpointProbe fallback;
    GatewayEndpointProbe local;
    bool has_fallback;
    bool has_local;
    bool all_ok;
} ModelGatewayProbeResult;

/* Non-destructive HTTP pre-flight health & authentication probe */
ModelGatewayProbeResult model_gateway_preflight_probe(const ModelGateway *gw);
void model_gateway_probe_result_free(ModelGatewayProbeResult *res);
void model_gateway_print_probe_report(const ModelGatewayProbeResult *res);

/* Championship & UAE Ecosystem Model Presets */
typedef struct {
    const char *name;
    const char *model_name;
    const char *endpoint;
    const char *description;
    bool is_airgap;
} ModelPresetConfig;

const ModelPresetConfig *model_preset_get(const char *name);
void model_presets_print_list(void);

#endif

