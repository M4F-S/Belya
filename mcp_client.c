#include "common.h"
#include "mcp_client.h"
#include "mcp_http.h"
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>

static char *read_line_timeout(int fd, int timeout_sec) {
    DynString ds = dyn_str_new();
    struct timeval start, now;
    gettimeofday(&start, NULL);

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags != -1) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    while (1) {
        char c;
        ssize_t bytes = read(fd, &c, 1);
        if (bytes > 0) {
            if (c == '\n') break;
            if (c != '\r') {
                char tmp[2] = {c, '\0'};
                dyn_str_append(&ds, tmp);
            }
        } else {
            gettimeofday(&now, NULL);
            double elapsed = (now.tv_sec - start.tv_sec) + (now.tv_usec - start.tv_usec) / 1000000.0;
            if (elapsed > timeout_sec) break;
            struct timespec ts = {0, 5000000L};
            nanosleep(&ts, NULL);
        }
    }
    if (ds.len == 0) {
        dyn_str_free(&ds);
        return NULL;
    }
    return ds.data;
}

static void safe_write(int fd, const char *data, size_t len) {
    while (len > 0) {
        ssize_t w = write(fd, data, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (w == 0) break;
        data += w;
        len -= (size_t)w;
    }
}

#define MCP_ENV_ALLOW_MAX 96
static char *g_mcp_env_allow[MCP_ENV_ALLOW_MAX];
static int g_mcp_env_allow_count = 0;

/* Keep a config-declared variable (mcp_servers.json "env") in MCP children.
   Every variable not listed here or in the fixed runtime allowlist is dropped
   before exec: the daemon environment holds MODEL_API_KEY, OPENROUTER_API_KEY,
   TELEGRAM_BOT_TOKEN, Slack/Discord/Tavily keys and GIT_SSH_COMMAND, which a
   third-party npm/uv MCP server has no business reading. */
void mcp_client_allow_env(const char *name) {
    if (!name || !*name || g_mcp_env_allow_count >= MCP_ENV_ALLOW_MAX) return;
    for (int i = 0; i < g_mcp_env_allow_count; i++) {
        if (strcmp(g_mcp_env_allow[i], name) == 0) return;
    }
    char *dup = strdup(name);
    if (!dup) return;
    g_mcp_env_allow[g_mcp_env_allow_count++] = dup;
}

static void mcp_child_scrub_environment(void) {
    static const char *const keep[] = {
        "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "LC_ALL", "LC_CTYPE",
        "LC_COLLATE", "LC_NUMERIC", "LC_TIME", "LC_MESSAGES", "TERM", "TZ", "TMPDIR",
        "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME",
        "XDG_RUNTIME_DIR", "SSL_CERT_FILE", "SSL_CERT_DIR", "CURL_CA_BUNDLE",
        "NODE_EXTRA_CA_CERTS", "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY",
        "http_proxy", "https_proxy", "no_proxy", "npm_config_cache",
        "npm_config_prefix", "npm_config_registry", "UV_CACHE_DIR", "UV_INDEX_URL",
    };
    enum { ENV_MAX = 128 };
    const char *names[ENV_MAX];
    char *vals[ENV_MAX];
    int n = 0;
    size_t kc = sizeof(keep) / sizeof(keep[0]);
    for (size_t i = 0; i < kc && n < ENV_MAX; i++) {
        const char *v = getenv(keep[i]);
        if (!v) continue;
        char *d = strdup(v);
        if (d) { names[n] = keep[i]; vals[n] = d; n++; }
    }
    for (int i = 0; i < g_mcp_env_allow_count && n < ENV_MAX; i++) {
        const char *v = getenv(g_mcp_env_allow[i]);
        if (!v) continue;
        char *d = strdup(v);
        if (d) { names[n] = g_mcp_env_allow[i]; vals[n] = d; n++; }
    }
    clearenv();
    for (int i = 0; i < n; i++) {
        setenv(names[i], vals[i], 1);
        free(vals[i]);
    }
}

static MCPConfineFn g_confine_fn = NULL;
static const char *g_confine_ws = NULL;

void mcp_client_set_confine_hook(MCPConfineFn fn, const char *workspace) {
    g_confine_fn = fn;
    g_confine_ws = workspace;
}

MCPClient *mcp_client_start(const char *command_line) {
    if (!command_line || strlen(command_line) == 0) return NULL;

    int stdin_pipe[2];
    int stdout_pipe[2];

    if (pipe(stdin_pipe) == -1 || pipe(stdout_pipe) == -1) return NULL;
    /* Close-on-exec on our own ends so other forks (next MCP server) do not
       inherit them; dup2() below clears the flag on the child's stdin/stdout. */
    for (int k = 0; k < 2; k++) {
        fcntl(stdin_pipe[k], F_SETFD, FD_CLOEXEC);
        fcntl(stdout_pipe[k], F_SETFD, FD_CLOEXEC);
    }

    pid_t pid = fork();
    if (pid == -1) {
        close(stdin_pipe[0]); close(stdin_pipe[1]);
        close(stdout_pipe[0]); close(stdout_pipe[1]);
        return NULL;
    }

    if (pid == 0) {
        // Child
        close(stdin_pipe[1]);
        dup2(stdin_pipe[0], STDIN_FILENO);
        close(stdin_pipe[0]);

        close(stdout_pipe[0]);
        dup2(stdout_pipe[1], STDOUT_FILENO);
        close(stdout_pipe[1]);

        /* Close every inherited descriptor above stderr: the mesh listening
           socket, other MCP servers' stdio pipes, journal handles, ... An MCP
           server must talk only over its own stdin/stdout. */
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 65536) max_fd = 1024;
        for (int fd = 3; fd < (int)max_fd; fd++) close(fd);

        /* Do not hand the daemon's credentials to an MCP server. */
        mcp_child_scrub_environment();

        if (!getenv("XDG_CACHE_HOME")) setenv("XDG_CACHE_HOME", "/tmp/.cache", 1);
        if (!getenv("npm_config_cache")) setenv("npm_config_cache", "/tmp/.npm", 1);
        if (!getenv("UV_CACHE_DIR")) setenv("UV_CACHE_DIR", "/tmp/.uv_cache", 1);

        /* An MCP server is an arbitrary command line. Confine it to the
           workspace before exec so a model-authored one cannot outlive the
           boundary the rest of the tools run under. The hook may _exit(126)
           when the kernel refuses, which is the intended fail-closed path.
           Cache dirs are forced inside the boundary first: npx and uv write to
           $HOME by default, which Landlock refuses and which turns every npm
           server into an EACCES at startup. */
        if (g_confine_fn && g_confine_ws && *g_confine_ws) {
            setenv("XDG_CACHE_HOME", "/tmp/.cache", 1);
            setenv("npm_config_cache", "/tmp/.npm", 1);
            setenv("UV_CACHE_DIR", "/tmp/.uv_cache", 1);
            /* Package managers also keep installed tools/state in $HOME, which
               the jail makes read-only: uv fails with "Could not create
               temporary file ... Permission denied". Allow exactly those dirs
               for MCP children (never for the agent's own shell). */
            const char *home = getenv("HOME");
            if (home && *home) {
                char extra[2048];
                /* Known tool-state dirs. BELYA_MCP_EXTRA_WRITE appends more
                   (colon separated) so a new server can be accommodated without
                   rebuilding. */
                snprintf(extra, sizeof extra,
                         "%s/.local/share:%s/.cache:%s/.npm:%s/.config:%s/.serena",
                         home, home, home, home, home);
                const char *more = getenv("BELYA_MCP_EXTRA_WRITE");
                if (more && *more) {
                    size_t used = strlen(extra);
                    snprintf(extra + used, sizeof extra - used, ":%s", more);
                }
                setenv("BELYA_SANDBOX_EXTRA_WRITE", extra, 1);
            }
            g_confine_fn(g_confine_ws);
        }

        execl("/bin/sh", "sh", "-c", command_line, (char *)NULL);
        _exit(127);
    }

    // Parent
    close(stdin_pipe[0]);
    close(stdout_pipe[1]);

    MCPClient *client = calloc(1, sizeof(MCPClient));
    if (!client) {
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        return NULL;
    }
    client->command = xstrdup(command_line);
    client->stdin_fd = stdin_pipe[1];
    client->stdout_fd = stdout_pipe[0];
    client->pid = pid;
    client->transport = MCP_TRANSPORT_STDIO;
    client->request_id = 1;

    // Send initialize request
    JsonValue *init_req = json_create_object();
    json_obj_add(init_req, "jsonrpc", json_create_string("2.0"));
    json_obj_add(init_req, "id", json_create_number(client->request_id++));
    json_obj_add(init_req, "method", json_create_string("initialize"));

    JsonValue *params = json_create_object();
    json_obj_add(params, "protocolVersion", json_create_string("2024-11-05"));
    json_obj_add(params, "capabilities", json_create_object());
    JsonValue *cinfo = json_create_object();
    json_obj_add(cinfo, "name", json_create_string("belya"));
    json_obj_add(cinfo, "version", json_create_string("1.0"));
    json_obj_add(params, "clientInfo", cinfo);
    json_obj_add(init_req, "params", params);

    char *req_str = json_serialize(init_req);
    json_free(init_req);
    if (!req_str) {
        mcp_client_close(client);
        return NULL;
    }

    safe_write(client->stdin_fd, req_str, strlen(req_str));
    safe_write(client->stdin_fd, "\n", 1);
    free(req_str);

    // Read initialize response
    int init_timeout = 15;
    const char *to_env = getenv("MCP_INIT_TIMEOUT_SEC");
    if (to_env && atoi(to_env) > 0) init_timeout = atoi(to_env);

    JsonValue *init_resp = NULL;
    time_t init_start = time(NULL);
    while (!init_resp && (time(NULL) - init_start) < init_timeout) {
        char *resp_str = read_line_timeout(client->stdout_fd, 3);
        if (!resp_str) continue;
        const char *p = resp_str;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '{') {
            init_resp = json_parse(p);
        }
        free(resp_str);
    }
    if (!init_resp) {
        mcp_client_close(client);
        return NULL;
    }
    json_free(init_resp);

    // Send initialized notification
    const char *notif = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
    safe_write(client->stdin_fd, notif, strlen(notif));

    client->connected = true;
    return client;
}

static JsonValue *json_deep_copy(const JsonValue *v) {
    if (!v) return NULL;
    char *s = json_serialize(v);
    if (!s) return NULL;
    JsonValue *copy = json_parse(s);
    free(s);
    return copy;
}

JsonValue *mcp_client_request(MCPClient *client, const char *method, JsonValue *params) {
    if (!client || !client->connected) return NULL;

    if (client->transport == MCP_TRANSPORT_HTTP) {
        return mcp_http_request(client, method, params);
    }

    JsonValue *req = json_create_object();
    json_obj_add(req, "jsonrpc", json_create_string("2.0"));
    json_obj_add(req, "id", json_create_number(client->request_id++));
    json_obj_add(req, "method", json_create_string(method));
    if (params) {
        /* H25: json_obj_add() takes ownership and req is freed below, before
           the caller is done with params. Hand over a private copy so the
           caller's tree is never owned (and never double-freed) here. */
        JsonValue *params_copy = json_deep_copy(params);
        if (!params_copy) {
            json_free(req);
            return NULL;
        }
        json_obj_add(req, "params", params_copy);
    }

    char *req_str = json_serialize(req);
    json_free(req);
    if (!req_str) return NULL;

    safe_write(client->stdin_fd, req_str, strlen(req_str));
    safe_write(client->stdin_fd, "\n", 1);
    free(req_str);

    int req_timeout = 15;
    const char *req_to_env = getenv("MCP_REQ_TIMEOUT_SEC");
    if (req_to_env && atoi(req_to_env) > 0) req_timeout = atoi(req_to_env);

    JsonValue *resp = NULL;
    time_t req_start = time(NULL);
    while (!resp && (time(NULL) - req_start) < req_timeout) {
        char *resp_str = read_line_timeout(client->stdout_fd, 3);
        if (!resp_str) continue;
        const char *p = resp_str;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '{') {
            resp = json_parse(p);
        }
        free(resp_str);
    }
    return resp;
}

JsonValue *mcp_client_list_tools(MCPClient *client) {
    JsonValue *resp = mcp_client_request(client, "tools/list", NULL);
    if (!resp) return NULL;

    JsonValue *result = json_obj_get(resp, "result");
    if (!result) {
        json_free(resp);
        return NULL;
    }

    JsonValue *tools = json_obj_get(result, "tools");
    if (!tools) {
        json_free(resp);
        return NULL;
    }

    // Clone tools array so we can free the wrapper resp
    char *tools_str = json_serialize(tools);
    json_free(resp);
    if (!tools_str) return NULL;

    JsonValue *tools_clone = json_parse(tools_str);
    free(tools_str);
    return tools_clone;
}

char *mcp_client_call_tool(MCPClient *client, const char *tool_name, const JsonValue *arguments) {
    if (!client || !client->connected) return xstrdup("Error: MCP client not connected.");

    JsonValue *params = json_create_object();
    json_obj_add(params, "name", json_create_string(tool_name));
    /* H25: the caller still owns `arguments`; pass a copy and let json_free
       below release only what this function allocated. */
    JsonValue *args_copy = arguments ? json_deep_copy(arguments) : json_create_object();
    if (!args_copy) {
        json_free(params);
        return xstrdup("Error: failed to copy MCP tool arguments.");
    }
    json_obj_add(params, "arguments", args_copy);

    JsonValue *resp = mcp_client_request(client, "tools/call", params);
    json_free(params);

    if (!resp) return xstrdup("Error: MCP server request timed out or returned empty response.");

    JsonValue *err_obj = json_obj_get(resp, "error");
    if (err_obj) {
        const char *m = json_obj_get_str(err_obj, "message");
        DynString err_ds = dyn_str_new();
        dyn_str_appendf(&err_ds, "MCP Error: %s", m ? m : "Unknown error");
        json_free(resp);
        return err_ds.data;
    }

    JsonValue *result = json_obj_get(resp, "result");
    if (!result) {
        json_free(resp);
        return xstrdup("Error: Missing result in MCP response.");
    }

    JsonValue *content = json_obj_get(result, "content");
    DynString out = dyn_str_new();

    if (content && content->type == JSON_ARRAY) {
        for (size_t i = 0; i < content->u.array.count; i++) {
            JsonValue *item = content->u.array.items[i];
            const char *text = json_obj_get_str(item, "text");
            if (text) {
                dyn_str_append(&out, text);
            }
        }
    } else {
        char *serialized = json_serialize(result);
        if (serialized) {
            dyn_str_append(&out, serialized);
            free(serialized);
        }
    }

    json_free(resp);
    if (out.len == 0) dyn_str_append(&out, "Tool execution completed with empty result.");
    return out.data;
}

void mcp_client_close(MCPClient *client) {
    if (!client) return;
    client->connected = false;

    if (client->transport == MCP_TRANSPORT_STDIO) {
        if (client->stdin_fd >= 0) close(client->stdin_fd);
        if (client->stdout_fd >= 0) close(client->stdout_fd);
        if (client->pid > 0) {
            kill(client->pid, SIGTERM);
            struct timespec ts = {0, 50000000L};
            nanosleep(&ts, NULL);
            waitpid(client->pid, NULL, WNOHANG);
        }
    }

    if (client->command) free(client->command);
    if (client->url) free(client->url);
    if (client->bearer_token) free(client->bearer_token);
    if (client->session_id) free(client->session_id);
    if (client->negotiated_version) free(client->negotiated_version);
    free(client);
}
