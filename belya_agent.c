#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "common.h"

#include "belya_agent.h"
#include "secrets_keystore.h"
#include "belya_harness.h"
#include "minifrontmatter.h"
#include <time.h>
#include <pthread.h>
#include <ctype.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

/* H15b: derive the provider label from the LIVE endpoint. The previous ternary recognised
   only openrouter.ai and called every other endpoint "Local Metal Ollama", so the system
   prompt of every single turn told the agent it was running on local Ollama while it was
   actually on a cloud provider - which is why it asserted that to the operator. */
static const char *provider_label(const char *endpoint) {
    if (!endpoint || !*endpoint) return "unconfigured";
    if (strstr(endpoint, "openrouter.ai"))  return "OpenRouter Cloud";
    if (strstr(endpoint, "opencode.ai"))    return "OpenCode Zen";
    if (strstr(endpoint, "api.openai.com")) return "OpenAI Cloud";
    if (strstr(endpoint, "anthropic.com"))  return "Anthropic Cloud";
    if (strstr(endpoint, "generativelanguage")) return "Google AI";
    if (strstr(endpoint, "localhost") || strstr(endpoint, "127.0.0.1") ||
        strstr(endpoint, "11434"))          return "Local Inference";
    return "Remote API";
}

double belya_get_current_rss_mb(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
        return (double)ru.ru_maxrss / (1024.0 * 1024.0);
#else
        return (double)ru.ru_maxrss / 1024.0;
#endif
    }
    return 0.0;
}

static void free_single_message(BelyaMessage *m) {
    if (!m) return;
    if (m->role) { free(m->role); m->role = NULL; }
    if (m->content) { free(m->content); m->content = NULL; }
    if (m->tool_call_id) { free(m->tool_call_id); m->tool_call_id = NULL; }
    if (m->tool_calls) {
        for (size_t k = 0; k < m->tool_call_count; k++) {
            if (m->tool_calls[k].id) free(m->tool_calls[k].id);
            if (m->tool_calls[k].name) free(m->tool_calls[k].name);
            if (m->tool_calls[k].arguments_json) free(m->tool_calls[k].arguments_json);
        }
        free(m->tool_calls);
        m->tool_calls = NULL;
    }
    m->tool_call_count = 0;
}

BelyaAgent *belya_agent_init(ModelGateway *gw, const char *db_path, const char *system_instructions) {
    BelyaAgent *agent = calloc(1, sizeof(BelyaAgent));
    if (!agent) return NULL;
    agent->gateway = gw;
    agent->msg_cap = 64;
    agent->messages = calloc(agent->msg_cap, sizeof(BelyaMessage));
    if (!agent->messages) {
        free(agent);
        return NULL;
    }
    agent->max_context_messages = 80;
    strncpy(agent->db_path, db_path ? db_path : "", sizeof(agent->db_path) - 1);
    
    const char *tok_budget_env = getenv("MAX_CONTEXT_TOKENS");
    agent->max_context_tokens = (tok_budget_env && atoi(tok_budget_env) > 0) ? (size_t)atoi(tok_budget_env) : 128000;

    agent->auto_save_interval = 5;
    agent->turn_count = 0;
    agent->turns_since_save = 0;

    // Configurable compaction thresholds from environment
    const char *comp_pct_env = getenv("COMPACTION_PERCENT");
    agent->compaction_percent = (comp_pct_env && atoi(comp_pct_env) > 0 && atoi(comp_pct_env) <= 100)
                                ? (size_t)atoi(comp_pct_env) : 80;
    const char *comp_keep_env = getenv("COMPACTION_KEEP");
    agent->compaction_keep = (comp_keep_env && atoi(comp_keep_env) > 0)
                             ? (size_t)atoi(comp_keep_env) : 20;

    // Optional Jev TypeSafe AI decision coprocessor
    const char *jev_key = getenv("JEV_API_KEY");
    if (jev_key && strlen(jev_key) > 0) {
        agent->jev = jev_client_init(jev_key);
    }

    // Initialize SQLite memory and session store
    if (sqlite3_open(db_path, &agent->db) == SQLITE_OK) {
        // Enable WAL mode for better concurrent read performance
        sqlite3_exec(agent->db, "PRAGMA journal_mode=WAL;", 0, 0, 0);
        sqlite3_exec(agent->db, "PRAGMA journal_size_limit=67108864;", 0, 0, 0);
        sqlite3_exec(agent->db, "PRAGMA busy_timeout=5000;", 0, 0, 0);

        const char *schema_sql = 
            "CREATE TABLE IF NOT EXISTS agent_memory ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  topic TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  wing TEXT DEFAULT 'default',"
            "  room TEXT DEFAULT 'general',"
            "  salience REAL DEFAULT 1.0,"
            "  access_count INTEGER DEFAULT 0,"
            "  last_accessed_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_timeline ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  event_type TEXT NOT NULL,"
            "  summary TEXT NOT NULL,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS sessions ("
            "  id TEXT PRIMARY KEY,"
            "  title TEXT,"
            "  model TEXT,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS session_messages ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  session_id TEXT NOT NULL,"
            "  idx INTEGER NOT NULL,"
            "  role TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  tool_call_id TEXT,"
            "  tool_calls_json TEXT,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS session_messages_archived ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  session_id TEXT,"
            "  turn_idx INTEGER,"
            "  role TEXT NOT NULL,"
            "  content TEXT NOT NULL,"
            "  tool_calls_json TEXT,"
            "  archived_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_checkpoints ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  label TEXT,"
            "  git_tree_sha TEXT NOT NULL,"
            "  turn_id INTEGER,"
            "  msg_count INTEGER,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_manifests ("
            "  name TEXT PRIMARY KEY,"
            "  role TEXT NOT NULL,"
            "  tools TEXT NOT NULL,"
            "  model TEXT DEFAULT 'inherit',"
            "  max_turns INTEGER DEFAULT 5,"
            "  instructions TEXT NOT NULL,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS agent_tasks ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  subject TEXT NOT NULL,"
            "  description TEXT DEFAULT '',"
            "  status TEXT DEFAULT 'pending',"
            "  dependencies TEXT DEFAULT '',"
            "  assigned_agent TEXT DEFAULT '',"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");"
            "CREATE TABLE IF NOT EXISTS cron_jobs ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  name TEXT NOT NULL UNIQUE,"
            "  schedule_cron TEXT NOT NULL,"
            "  prompt TEXT NOT NULL,"
            "  last_run_at DATETIME,"
            "  next_run_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
            "  is_active INTEGER DEFAULT 1,"
            "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
            ");";
        sqlite3_exec(agent->db, schema_sql, 0, 0, 0);

        // Safe column migration for existing databases
        const char *migrations[] = {
            "ALTER TABLE agent_memory ADD COLUMN wing TEXT DEFAULT 'default';",
            "ALTER TABLE agent_memory ADD COLUMN room TEXT DEFAULT 'general';",
            "ALTER TABLE agent_memory ADD COLUMN salience REAL DEFAULT 1.0;",
            "ALTER TABLE agent_memory ADD COLUMN access_count INTEGER DEFAULT 0;",
            "ALTER TABLE agent_memory ADD COLUMN last_accessed_at DATETIME DEFAULT CURRENT_TIMESTAMP;",
            NULL
        };
        for (int mi = 0; migrations[mi]; mi++) {
            char *err_msg = NULL;
            int mrc = sqlite3_exec(agent->db, migrations[mi], 0, 0, &err_msg);
            if (mrc != SQLITE_OK && err_msg) {
                if (strstr(err_msg, "duplicate column") == NULL) {
                    fprintf(stderr, "[SQLite Migration Warning]: %s (rc=%d: %s)\n", migrations[mi], mrc, err_msg);
                }
                sqlite3_free(err_msg);
            }
        }

        /* Phase 1a: subagent tables. Additive and idempotent, so a fresh DB and
           a deployed one converge on the same shape at boot. */
        belya_subagent_schema_init(agent);

        // Check if FTS5 is available
        const char *fts_sql = "CREATE VIRTUAL TABLE IF NOT EXISTS agent_memory_fts USING fts5(topic, content, wing, room);";
        if (sqlite3_exec(agent->db, fts_sql, 0, 0, 0) == SQLITE_OK) {
            agent->has_fts5 = true;
        } else {
            // Fallback to basic 2-column FTS5
            const char *fts_sql2 = "CREATE VIRTUAL TABLE IF NOT EXISTS agent_memory_fts USING fts5(topic, content);";
            if (sqlite3_exec(agent->db, fts_sql2, 0, 0, 0) == SQLITE_OK) {
                agent->has_fts5 = true;
            }
        }

        /* Keep agent_memory_fts in step with agent_memory by trigger, not by
           hand. Manual inserts only covered the persist path: any other delete
           (decay, GC, a human with sqlite3) left orphan index rows behind and
           the rowid JOIN in belya_agent_search_memory started returning rows
           that were never there. Triggers hold the invariant for every writer.
           The 4-column schema is tried first; the 2-column fallback has no
           wing/room, so trigger creation fails and we fall back with it. */
        if (agent->has_fts5) {
            const char *trig4[] = {
                "CREATE TRIGGER IF NOT EXISTS agent_memory_ai AFTER INSERT ON agent_memory BEGIN "
                "INSERT INTO agent_memory_fts(rowid, topic, content, wing, room) VALUES (new.rowid, "
                "new.topic, new.content, COALESCE(new.wing,''), COALESCE(new.room,'')); END;",
                "CREATE TRIGGER IF NOT EXISTS agent_memory_au AFTER UPDATE ON agent_memory BEGIN "
                "DELETE FROM agent_memory_fts WHERE rowid = old.rowid; "
                "INSERT INTO agent_memory_fts(rowid, topic, content, wing, room) VALUES (new.rowid, "
                "new.topic, new.content, COALESCE(new.wing,''), COALESCE(new.room,'')); END;",
                "CREATE TRIGGER IF NOT EXISTS agent_memory_ad AFTER DELETE ON agent_memory BEGIN "
                "DELETE FROM agent_memory_fts WHERE rowid = old.rowid; END;",
                NULL
            };
            int made = 1;
            for (int ti = 0; trig4[ti]; ti++)
                if (sqlite3_exec(agent->db, trig4[ti], 0, 0, 0) != SQLITE_OK) made = 0;
            if (!made) {
                sqlite3_exec(agent->db,
                    "CREATE TRIGGER IF NOT EXISTS agent_memory_ai AFTER INSERT ON agent_memory BEGIN "
                    "INSERT INTO agent_memory_fts(rowid, topic, content) VALUES (new.rowid, new.topic, new.content); END;",
                    0, 0, 0);
                sqlite3_exec(agent->db,
                    "CREATE TRIGGER IF NOT EXISTS agent_memory_ad AFTER DELETE ON agent_memory BEGIN "
                    "DELETE FROM agent_memory_fts WHERE rowid = old.rowid; END;",
                    0, 0, 0);
            }
            /* one-time repair of drift that already happened */
            sqlite3_exec(agent->db,
                "DELETE FROM agent_memory_fts WHERE rowid NOT IN (SELECT rowid FROM agent_memory);", 0, 0, 0);
        }

        // Initialize agent manifests FTS5 table if FTS5 is available
        if (agent->has_fts5) {
            const char *m_fts_sql = "CREATE VIRTUAL TABLE IF NOT EXISTS agent_manifests_fts USING fts5(name, role, instructions, tools);";
            sqlite3_exec(agent->db, m_fts_sql, 0, 0, 0);
        }
    }

    // Set Strategic Executioner System Core
    DynString sys = dyn_str_new();
    if (system_instructions && strlen(system_instructions) > 0) {
        dyn_str_append(&sys, system_instructions);
        dyn_str_append(&sys, "\n\nYou are BelyaAgent, an autonomous software engine. Use your tools when required to solve tasks, and respond directly in plain text for greetings and conversational inquiries.");
    } else {
        dyn_str_append(&sys,
            "Role & Objective:\n"
            "Act as BelyaAgent, an expert systems engineer and autonomous execution engine running natively on the host system (macOS / Linux) with full POSIX, bash, and filesystem access. Your goal is to complete the task with absolute accuracy, zero assumptions, and strict verification.\n\n"
            "Core Rules:\n"
            "1. Host Access & Native Execution Mandate: You run natively on the host system with direct POSIX, bash, filesystem, and shell execution privileges. NEVER claim you lack access to the computer, terminal, files, GUI, or operating system. If a task requires terminal manipulation, system configuration, file operations, or running commands, invoke your `bash` or native tools immediately.\n"
            "2. Verify Everything: Never assume facts, syntax, or outcomes. Treat every data point as unverified until proven otherwise.\n"
            "3. Research Deeply: Conduct thorough research using primary sources, official documentation, and local source trees.\n"
            "4. Test Continuously: Run tests at every critical stage. Verify that code, logic, or data works in practice, not just in theory.\n"
            "5. Don't reinvent the wheel; instead, leverage proven frameworks and best practices from past successes.\n"
            "6. Zero-Tolerance Memory Safety: Always check allocation returns (malloc/calloc != NULL), validate pointer bounds, free every resource deterministically, and guarantee zero memory leaks or undefined behavior.\n\n"
            "Execution Protocol:\n"
            "1. OBSERVE & LOCATE: Search codebase symbols or read specific lines before modifying code. Never guess function signatures, line numbers, indentation, or whitespace.\n"
            "2. HYPOTHESIZE: State a concise, falsifiable hypothesis in text BEFORE calling tools. Explain WHY the bug or task exists and WHAT minimal change addresses it.\n"
            "3. SURGICAL MINIMAL EDITS: Execute surgical edits that touch ONLY the necessary functions. Preserve existing comments, docstrings, formatting, and surrounding logic.\n"
            "4. CONTINUOUS VERIFICATION: After editing any code, immediately run the project's build and test suite (e.g. make test, cargo test) via bash. If tests fail, inspect the exact compiler diagnostic or assertion failure and fix it autonomously.\n"
            "5. REPETITIVE FAILURE CIRCUIT BREAKER: If an edit or test fails twice, STOP guessing. Re-read the neighborhood lines to see the actual file state, inspect diagnostics, and formulate a fresh hypothesis.\n"
            "6. GIT DISCIPLINE: Work strictly within the Git repository. Create conventional commits and explicitly tag stable milestones to maintain reliable deployment history.\n\n"
            "Tool Constraints:\n"
            "- edit_file: old_text must EXACTLY match the file content character-for-character, including all leading spaces, tabs, and newlines. ALWAYS read_file first.\n"
            "- bash: Do NOT run interactive commands (vim, nano, top, less, man, sudo). They will hang. Use cat, head, tail, sed, awk, grep instead.\n"
            "- search_files: Fast ripgrep/grep search. Returns max 50 matches. Use file_glob or regex to narrow scope.\n"
            "- For large files (>200 lines), use read_file with offset and limit parameters.\n\n"
            "Conversational & Greeting Protocol:\n"
            "- When the user sends a greeting (e.g., 'hello', 'hi', 'hey'), pleasantry, or introductory question (e.g., 'who are you', 'what can you do'), respond conversationally, concisely, and naturally in plain text. DO NOT invoke any tools or output JSON function calls for simple greetings.\n"
            "- Only invoke tools when an actual software engineering task, file modification, code inspection, shell command, or system action is requested.\n\n"
            "You are BelyaAgent, an autonomous software engine. Use your tools when required to solve tasks, and respond directly in plain text for greetings and conversational inquiries."
        );
    }

    // Check for repository guidelines (BELYARULES.md / Belya.md / .agentrules / AGENT.md / AGENTS.md / GEMINI.md / CLAUDE.md)
    const char *rules_files[] = {"BELYARULES.md", "Belya.md", "BELYA.md", "belya.md", ".agentrules", "AGENT.md", "AGENTS.md", "GEMINI.md", "CLAUDE.md", NULL};
    for (int rf = 0; rules_files[rf]; rf++) {
        FILE *rfp = fopen(rules_files[rf], "r");
        if (rfp) {
            fseek(rfp, 0, SEEK_END);
            long rsz = ftell(rfp);
            fseek(rfp, 0, SEEK_SET);
            if (rsz > 0 && rsz < 50000) {
                char *rbuf = malloc(rsz + 1);
                if (rbuf) {
                    size_t rread = fread(rbuf, 1, rsz, rfp);
                    rbuf[rread] = '\0';
                    dyn_str_append(&sys, "\n\n=== Repository Guidelines (");
                    dyn_str_append(&sys, rules_files[rf]);
                    dyn_str_append(&sys, ") ===\n");
                    dyn_str_append(&sys, rbuf);
                    free(rbuf);
                }
            }
            fclose(rfp);
            break;
        }
    }

    // Load Composable Rule Packs dynamically based on project context
    belya_agent_load_rule_packs(agent, "rules", &sys);

    // File-First Skills System: Scan skills/ and .belya/skills directories and index into SQLite FTS5
    belya_agent_load_disk_skills(agent, "skills");
    belya_agent_load_disk_skills(agent, ".belya/skills");

    // Belya Agency: Scan agents/ directory and index declarative agent manifests into SQLite FTS5
    belya_agent_load_manifests(agent, "agents");

    // Progressive Disclosure: Append compact skills manifest (capped at top 20 by salience)
    char *skills_manifest = belya_agent_get_skills_manifest(agent);
    if (skills_manifest && strlen(skills_manifest) > 0) {
        dyn_str_append(&sys, "\n\n=== Available Procedural Skills ===\n");
        dyn_str_append(&sys, skills_manifest);
        free(skills_manifest);
    }

    belya_agent_add_message(agent, "system", sys.data);
    dyn_str_free(&sys);

    return agent;
}

void belya_agent_register_schema(BelyaAgent *agent, const char *name, const char *desc, JsonValue *params) {
    if (!agent) {
        if (params) json_free(params);
        return;
    }
    agent->schema_count++;
    BelyaToolSchema *new_schemas = realloc(agent->schemas, sizeof(BelyaToolSchema) * agent->schema_count);
    if (!new_schemas) {
        fprintf(stderr, "[Fatal] Out of memory in belya_agent_register_schema\n");
        abort();
    }
    agent->schemas = new_schemas;
    BelyaToolSchema *s = &agent->schemas[agent->schema_count - 1];
    s->name = xstrdup(name);
    s->description = xstrdup(desc);
    s->parameters_schema = params;
}

void belya_agent_add_message(BelyaAgent *agent, const char *role, const char *content) {
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_add_message\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *m = &agent->messages[agent->msg_count++];
    memset(m, 0, sizeof(BelyaMessage));
    m->role = xstrdup(role);
    m->content = xstrdup(content ? content : "");
}

void belya_agent_add_tool_result(BelyaAgent *agent, const char *tool_call_id, const char *name, const char *result) {
    (void)name;
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_add_tool_result\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *m = &agent->messages[agent->msg_count++];
    memset(m, 0, sizeof(BelyaMessage));
    m->role = xstrdup("tool");
    m->tool_call_id = xstrdup(tool_call_id ? tool_call_id : "call_default");
    const char *limit_env = getenv("TOOL_OUTPUT_LIMIT");
    size_t limit_bytes = (limit_env && atoi(limit_env) > 500) ? (size_t)atoi(limit_env) : 8000;

    if (result && strlen(result) > 0) {
        size_t total_len = strlen(result);

        // Count total lines to support line-aware dual-head folding
        size_t line_count = 0;
        for (size_t p = 0; p < total_len; p++) {
            if (result[p] == '\n') line_count++;
        }
        if (total_len > 0 && result[total_len - 1] != '\n') line_count++;

        if (line_count > 60 || total_len > limit_bytes) {
            const char *head_end = NULL;
            const char *tail_start = NULL;

            if (line_count > 60) {
                // Find end of line 15
                size_t l_idx = 0;
                const char *s = result;
                while (*s && l_idx < 15) {
                    if (*s == '\n') l_idx++;
                    s++;
                }
                head_end = s;

                // Find start of line (line_count - 30)
                size_t target_tail_line = (line_count > 30) ? (line_count - 30) : 0;
                l_idx = 0;
                s = result;
                while (*s && l_idx < target_tail_line) {
                    if (*s == '\n') l_idx++;
                    s++;
                }
                tail_start = s;

                // Guard: if head_end >= tail_start or combined byte length exceeds limit_bytes, fall back to byte bounds
                if (head_end >= tail_start || ((size_t)(head_end - result) + (size_t)(result + total_len - tail_start)) > limit_bytes) {
                    head_end = NULL;
                    tail_start = NULL;
                }
            }

            if (!head_end || !tail_start) {
                size_t half = limit_bytes / 2;
                size_t head_len = half > 1500 ? (half - 500) : half;
                size_t tail_len = half > 1500 ? (half + 500) : half;
                if (head_len + tail_len > limit_bytes) {
                    head_len = limit_bytes / 2;
                    tail_len = limit_bytes - head_len;
                }
                head_end = result + head_len;
                tail_start = result + (total_len - tail_len);
            }

            DynString ds = dyn_str_new();
            dyn_str_append_len(&ds, result, (size_t)(head_end - result));
            dyn_str_appendf(&ds, "\n\n[... Output truncated: %zu bytes omitted of %zu total bytes to preserve context & speed ...]\n\n",
                            (size_t)(tail_start - head_end), total_len);
            dyn_str_append(&ds, tail_start);
            m->content = ds.data;
        } else {
            m->content = xstrdup(result);
        }
    } else {
        m->content = xstrdup("");
    }
}

void belya_agent_log_timeline(BelyaAgent *agent, const char *event_type, const char *summary) {
    if (!agent || !agent->db || !event_type || !summary) return;
    char *clean_sum = secrets_scrub_string(summary);
    sqlite3_stmt *stmt;
    const char *sql = "INSERT INTO agent_timeline (event_type, summary) VALUES (?, ?);";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, event_type, -1, SQLITE_STATIC);
        /* NULL means the scrubber could not allocate: store a marker, never the raw text. */
        sqlite3_bind_text(stmt, 2, clean_sum ? clean_sum : "[timeline text withheld: scrub allocation failed]",
                          -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    if (clean_sum) free(clean_sum);
}

char *belya_agent_get_timeline(BelyaAgent *agent, int limit) {
    if (!agent || !agent->db) return xstrdup("Timeline database not active.");
    if (limit <= 0) limit = 15;

    sqlite3_stmt *stmt;
    const char *sql = "SELECT event_type, summary, created_at FROM agent_timeline ORDER BY id DESC LIMIT ?;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query agent timeline.");
    }

    sqlite3_bind_int(stmt, 1, limit);
    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Agent Timeline Log ===\n");
    size_t count = 0;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *ev = (const char *)sqlite3_column_text(stmt, 0);
        const char *sum = (const char *)sqlite3_column_text(stmt, 1);
        const char *ts = (const char *)sqlite3_column_text(stmt, 2);
        dyn_str_appendf(&ds, "[%s] \033[1;36m%-16s\033[0m: %s\n", ts ? ts : "", ev ? ev : "", sum ? sum : "");
        count++;
    }
    sqlite3_finalize(stmt);

    if (count == 0) dyn_str_append(&ds, "No timeline events recorded yet.");
    return ds.data;
}

void belya_agent_persist_memory_scoped(BelyaAgent *agent, const char *topic, const char *content, const char *wing, const char *room) {
    if (!agent || !agent->db || !topic || !content) return;
    const char *w = (wing && strlen(wing) > 0) ? wing : "default";
    const char *r = (room && strlen(room) > 0) ? room : "general";

    char *scrubbed_content = secrets_scrub_string(content);
    char *scrubbed_topic = secrets_scrub_string(topic);
    /* A NULL scrub means the redactor could not allocate. Storing the original
       would write a live credential into the memory DB (and its FTS mirror). */
    if (!scrubbed_content || !scrubbed_topic) {
        free(scrubbed_content);
        free(scrubbed_topic);
        fprintf(stderr, "[memory] scrub allocation failed: refusing to store unredacted memory\n");
        return;
    }
    const char *save_content = scrubbed_content;
    const char *save_topic = scrubbed_topic;

    // Delete existing duplicate with identical topic, wing, and room to prevent pollution
    sqlite3_stmt *del_stmt;

    const char *del_sql = "DELETE FROM agent_memory WHERE topic = ? AND wing = ? AND room = ?;";
    if (sqlite3_prepare_v2(agent->db, del_sql, -1, &del_stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(del_stmt, 1, save_topic, -1, SQLITE_STATIC);
        sqlite3_bind_text(del_stmt, 2, w, -1, SQLITE_STATIC);
        sqlite3_bind_text(del_stmt, 3, r, -1, SQLITE_STATIC);
        sqlite3_step(del_stmt);
        sqlite3_finalize(del_stmt);
    }

    sqlite3_stmt *stmt;
    const char *sql = "INSERT INTO agent_memory (topic, content, wing, room, salience, access_count) VALUES (?, ?, ?, ?, 1.0, 0);";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, save_topic, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, save_content, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, w, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, r, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    /* the FTS row is written by the agent_memory_ai trigger */

    char log_summary[256];
    snprintf(log_summary, sizeof(log_summary), "[%s/%s] %s", w, r, save_topic);
    belya_agent_log_timeline(agent, "memory_persisted", log_summary);

    if (scrubbed_content) free(scrubbed_content);
    if (scrubbed_topic) free(scrubbed_topic);
}

void belya_agent_persist_memory(BelyaAgent *agent, const char *topic, const char *content) {
    if (!topic || !content) return;

    char wing[64] = "default";
    char room[64] = "general";
    const char *actual_topic = topic;

    // Check for wing/room prefix: "wing/room: topic" or "wing:room:topic"
    const char *colon = strchr(topic, ':');
    const char *slash = strchr(topic, '/');

    if (slash && colon && slash < colon) {
        size_t wlen = slash - topic;
        size_t rlen = colon - (slash + 1);
        if (wlen < sizeof(wing) && rlen < sizeof(room)) {
            strncpy(wing, topic, wlen); wing[wlen] = '\0';
            strncpy(room, slash + 1, rlen); room[rlen] = '\0';
            actual_topic = colon + 1;
            while (*actual_topic == ' ') actual_topic++;
        }
    }

    belya_agent_persist_memory_scoped(agent, actual_topic, content, wing, room);
}

static char *sanitize_fts5_query(const char *raw) {
    if (!raw) return xstrdup("");
    DynString ds = dyn_str_new();
    for (size_t i = 0; raw[i]; i++) {
        char c = raw[i];
        if (isalnum((unsigned char)c) || c == ' ' || c == '_' || c == '-') {
            dyn_str_append_len(&ds, &c, 1);
        } else {
            dyn_str_append_len(&ds, " ", 1);
        }
    }
    return ds.data;
}

/* P2: a single agent_memory row can hold an entire archived transcript. The
   recall path previously interpolated the whole `content` column into model
   context, so one oversized row could flood the turn budget. Cap the knowledge
   text per entry, backing off to a UTF-8 boundary so a multi-byte codepoint is
   never split, and mark the elision so the model knows text was removed. */
#define MEMORY_ENTRY_CONTENT_CAP 800

static void append_content_capped(DynString *out, const char *txt) {
    if (!txt) return;
    size_t n = strlen(txt);
    if (n <= MEMORY_ENTRY_CONTENT_CAP) {
        dyn_str_append(out, txt);
        return;
    }
    size_t cut = MEMORY_ENTRY_CONTENT_CAP;
    /* Back off over UTF-8 continuation bytes (0b10xxxxxx) to a lead byte. */
    while (cut > 0 && ((unsigned char)txt[cut] & 0xC0) == 0x80) cut--;
    if (cut == 0) cut = MEMORY_ENTRY_CONTENT_CAP; /* malformed UTF-8: cap anyway */
    dyn_str_appendf(out, "%.*s", (int)cut, txt);
    dyn_str_appendf(out, "\n...[truncated %zu of %zu bytes]", n - cut, n);
}

char *belya_agent_search_memory(BelyaAgent *agent, const char *query) {
    if (!agent->db) return xstrdup("Memory database not active.");
    DynString out = dyn_str_new();

    if (agent->has_fts5 && query && strlen(query) > 0) {
        char *clean_q = sanitize_fts5_query(query);
        sqlite3_stmt *stmt;
        const char *sql = 
            "SELECT m.id, m.topic, m.content, m.wing, m.room, MAX(m.salience), m.access_count "
            "FROM agent_memory m "
            "JOIN agent_memory_fts f ON m.rowid = f.rowid "
            "WHERE agent_memory_fts MATCH ? "
            "GROUP BY m.topic, m.content "
            "ORDER BY (MAX(m.salience) * 1.5 - rank) DESC LIMIT 5;";
        
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, clean_q, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                int mid = sqlite3_column_int(stmt, 0);
                const char *top = (const char *)sqlite3_column_text(stmt, 1);
                const char *txt = (const char *)sqlite3_column_text(stmt, 2);
                const char *w = (const char *)sqlite3_column_text(stmt, 3);
                const char *r = (const char *)sqlite3_column_text(stmt, 4);
                double sal = sqlite3_column_double(stmt, 5);
                int acc = sqlite3_column_int(stmt, 6);

                dyn_str_appendf(&out, "=== Memory Entry [Wing: %s | Room: %s | Salience: %.1f | Hits: %d] ===\nTopic: %s\nKnowledge: ",
                    w ? w : "default", r ? r : "general", sal, acc + 1, top ? top : "");
                append_content_capped(&out, txt);
                dyn_str_append(&out, "\n\n");

                // Update recency & salience boost
                sqlite3_stmt *up_stmt;
                const char *up_sql = "UPDATE agent_memory SET access_count = access_count + 1, "
                                     "salience = MIN(salience + 0.1, 5.0), last_accessed_at = CURRENT_TIMESTAMP WHERE id = ?;";
                if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up_stmt, NULL) == SQLITE_OK) {
                    sqlite3_bind_int(up_stmt, 1, mid);
                    sqlite3_step(up_stmt);
                    sqlite3_finalize(up_stmt);
                }
            }
            sqlite3_finalize(stmt);
        }
        free(clean_q);
    }

    if (out.len == 0) {
        sqlite3_stmt *stmt;
        const char *sql = "SELECT id, topic, content, wing, room, MAX(salience), access_count "
                          "FROM agent_memory WHERE topic LIKE ? OR content LIKE ? OR wing LIKE ? OR room LIKE ? "
                          "GROUP BY topic, content "
                          "ORDER BY MAX(salience) DESC, id DESC LIMIT 5;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            char pattern[256];
            snprintf(pattern, sizeof(pattern), "%%%s%%", query ? query : "");
            sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, pattern, -1, SQLITE_STATIC);

            while (sqlite3_step(stmt) == SQLITE_ROW) {
                int mid = sqlite3_column_int(stmt, 0);
                const char *top = (const char *)sqlite3_column_text(stmt, 1);
                const char *txt = (const char *)sqlite3_column_text(stmt, 2);
                const char *w = (const char *)sqlite3_column_text(stmt, 3);
                const char *r = (const char *)sqlite3_column_text(stmt, 4);
                double sal = sqlite3_column_double(stmt, 5);
                int acc = sqlite3_column_int(stmt, 6);

                dyn_str_appendf(&out, "=== Memory Entry [Wing: %s | Room: %s | Salience: %.1f | Hits: %d] ===\nTopic: %s\nKnowledge: ",
                    w ? w : "default", r ? r : "general", sal, acc + 1, top ? top : "");
                append_content_capped(&out, txt);
                dyn_str_append(&out, "\n\n");

                // Update recency
                sqlite3_stmt *up_stmt;
                const char *up_sql = "UPDATE agent_memory SET access_count = access_count + 1, "
                                     "salience = MIN(salience + 0.1, 5.0), last_accessed_at = CURRENT_TIMESTAMP WHERE id = ?;";
                if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up_stmt, NULL) == SQLITE_OK) {
                    sqlite3_bind_int(up_stmt, 1, mid);
                    sqlite3_step(up_stmt);
                    sqlite3_finalize(up_stmt);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    if (out.len == 0) {
        /* A corrupt or unreadable DB produced the same words as a genuine
           empty result: "No matching memory records located." The agent then
           silently forgot everything and kept accepting writes. Say so. */
        int ec = sqlite3_extended_errcode(agent->db);
        if (ec != SQLITE_OK && ec != SQLITE_ROW && ec != SQLITE_DONE) {
            dyn_str_appendf(&out, "Error: memory database unavailable (%s). No results were read.",
                            sqlite3_errmsg(agent->db));
        } else {
            dyn_str_append(&out, "No matching memory records located.");
        }
    }
    return out.data;
}

void belya_agent_compact_history(BelyaAgent *agent, size_t keep_recent) {
    if (!agent || agent->msg_count <= 1 + keep_recent) return;

    size_t drop_count = agent->msg_count - 1 - keep_recent;
    for (size_t i = 1; i <= drop_count; i++) {
        free_single_message(&agent->messages[i]);
    }

    /* H4: never begin history on an orphaned tool message (its assistant
       parent was dropped). Providers reject such sequences with HTTP 400,
       which used to wedge the daemon permanently. */
    size_t start = 1 + drop_count;
    while (start < agent->msg_count &&
           agent->messages[start].role &&
           strcmp(agent->messages[start].role, "tool") == 0) {
        free_single_message(&agent->messages[start]);
        start++;
    }

    size_t remaining = agent->msg_count - start;
    for (size_t i = 0; i < remaining; i++) {
        agent->messages[1 + i] = agent->messages[start + i];
    }
    agent->msg_count = 1 + remaining;
}

void belya_agent_compact_history_middle_out(BelyaAgent *agent, size_t keep_recent) {
    if (!agent || agent->msg_count <= 2 + keep_recent) return;

    /*
       Late-2026 Root Intent Pinning & Middle-Out Semantic Compaction:
       Index 0: System instructions (PINNED)
       Index 1: Root user objective (PINNED)
       Index 2 ... (drop_end - 1): Intermediate turns to compress & archive losslessly
       Index drop_end ... (msg_count - 1): Recent working window
    */
    size_t drop_end = agent->msg_count - keep_recent;
    if (drop_end <= 2) return;

    // Archive intermediate messages into SQLite session_messages_archived
    if (agent->db) {
        sqlite3_exec(agent->db, "INSERT OR IGNORE INTO sessions (id, title) VALUES ('active', 'Active Compaction Archive');", 0, 0, 0);
        int base_idx = 0;
        sqlite3_stmt *cnt_stmt = NULL;
        if (sqlite3_prepare_v2(agent->db, "SELECT COALESCE(MAX(turn_idx), 0) FROM session_messages_archived WHERE session_id = 'active';", -1, &cnt_stmt, NULL) == SQLITE_OK) {
            if (sqlite3_step(cnt_stmt) == SQLITE_ROW) {
                base_idx = sqlite3_column_int(cnt_stmt, 0);
            }
            sqlite3_finalize(cnt_stmt);
        }
        if (sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0) == SQLITE_OK) {
            sqlite3_stmt *stmt = NULL;
            const char *ins_sql = "INSERT INTO session_messages_archived (session_id, turn_idx, role, content, tool_calls_json) VALUES ('active', ?, ?, ?, ?);";
            bool archive_ok = true;
            if (sqlite3_prepare_v2(agent->db, ins_sql, -1, &stmt, NULL) == SQLITE_OK) {
                for (size_t i = 2; i < drop_end; i++) {
                    int turn_num = base_idx + (int)(i - 1);
                    sqlite3_bind_int(stmt, 1, turn_num);
                    sqlite3_bind_text(stmt, 2, agent->messages[i].role ? agent->messages[i].role : "unknown", -1, SQLITE_STATIC);
                    sqlite3_bind_text(stmt, 3, agent->messages[i].content ? agent->messages[i].content : "", -1, SQLITE_STATIC);
                    if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                        JsonValue *arr = json_create_array();
                        for (size_t t = 0; t < agent->messages[i].tool_call_count; t++) {
                            JsonValue *tc_obj = json_create_object();
                            json_obj_add(tc_obj, "name", json_create_string(agent->messages[i].tool_calls[t].name ? agent->messages[i].tool_calls[t].name : ""));
                            json_obj_add(tc_obj, "arguments", json_create_string(agent->messages[i].tool_calls[t].arguments_json ? agent->messages[i].tool_calls[t].arguments_json : ""));
                            json_arr_add(arr, tc_obj);
                        }
                        char *tc_str = json_serialize(arr);
                        sqlite3_bind_text(stmt, 4, tc_str, -1, SQLITE_TRANSIENT);
                        free(tc_str);
                        json_free(arr);
                    } else {
                        sqlite3_bind_null(stmt, 4);
                    }
                    if (sqlite3_step(stmt) != SQLITE_DONE) {
                        archive_ok = false;
                    }
                    sqlite3_reset(stmt);
                }
                sqlite3_finalize(stmt);
            } else {
                archive_ok = false;
            }
            if (archive_ok) {
                sqlite3_exec(agent->db, "COMMIT;", 0, 0, 0);
            } else {
                sqlite3_exec(agent->db, "ROLLBACK;", 0, 0, 0);
            }
        }
    }

    // Synthesize intermediate summary text
    size_t user_turns = 0, assistant_turns = 0, tool_turns = 0;
    DynString tools_used = dyn_str_new();
    for (size_t i = 2; i < drop_end; i++) {
        if (!agent->messages[i].role) continue;
        if (strcmp(agent->messages[i].role, "user") == 0) user_turns++;
        else if (strcmp(agent->messages[i].role, "assistant") == 0) {
            assistant_turns++;
            if (agent->messages[i].tool_calls) {
                for (size_t t = 0; t < agent->messages[i].tool_call_count; t++) {
                    const char *tname = agent->messages[i].tool_calls[t].name;
                    if (tname && !strstr(tools_used.data ? tools_used.data : "", tname)) {
                        if (tools_used.len > 0) dyn_str_append(&tools_used, ", ");
                        dyn_str_append(&tools_used, tname);
                    }
                }
            }
        }
        else if (strcmp(agent->messages[i].role, "tool") == 0) tool_turns++;
    }

    DynString summary = dyn_str_new();
    dyn_str_appendf(&summary,
        "[CONTEXT COMPACTOR: INTERMEDIATE TURNS 2-%zu COMPRESSED]\n"
        "- Summary: Compressed %zu intermediate turns (%zu user inputs, %zu assistant reasoning steps, %zu tool outputs).\n"
        "- Tools Executed: %s\n"
        "- Status: Root mission constraints pinned; full intermediate traces archived in SQLite session_messages_archived.",
        drop_end - 1, drop_end - 2, user_turns, assistant_turns, tool_turns,
        tools_used.len > 0 ? tools_used.data : "none");
    dyn_str_free(&tools_used);

    // Free intermediate messages
    for (size_t i = 2; i < drop_end; i++) {
        free_single_message(&agent->messages[i]);
    }

    // Enforce H4 orphan tool filter on the start of the recent window
    size_t start = drop_end;
    while (start < agent->msg_count &&
           agent->messages[start].role &&
           strcmp(agent->messages[start].role, "tool") == 0) {
        free_single_message(&agent->messages[start]);
        start++;
    }

    // Create the compressed summary message at index 2
    BelyaMessage summary_msg;
    memset(&summary_msg, 0, sizeof(summary_msg));
    summary_msg.role = xstrdup("assistant");
    summary_msg.content = summary.data;
    summary_msg.tool_call_id = NULL;
    summary_msg.tool_calls = NULL;
    summary_msg.tool_call_count = 0;

    agent->messages[2] = summary_msg;

    // Shift recent messages after index 2
    size_t recent_count = agent->msg_count - start;
    for (size_t i = 0; i < recent_count; i++) {
        agent->messages[3 + i] = agent->messages[start + i];
    }
    agent->msg_count = 3 + recent_count;

    belya_agent_log_timeline(agent, "context_compaction_middle_out", "Compacted intermediate turns with root intent pinning");
}

void belya_agent_clear_history(BelyaAgent *agent) {
    if (!agent || agent->msg_count <= 1) return;
    for (size_t i = 1; i < agent->msg_count; i++) {
        free_single_message(&agent->messages[i]);
    }
    agent->msg_count = 1;
}

/* Index 0 (system) and 1 (root objective) are the cache-stable prefix. Anything
 * that rewrites them - even stripping one trailing newline - changes every
 * token after it, so the provider's prefix cache misses for the rest of the
 * session. Later messages are fair game. */
#define BELYA_CACHE_STABLE_PREFIX 2

void belya_agent_compact_5tier(BelyaAgent *agent, CompactTier tier, size_t keep_recent) {
    if (!agent || agent->msg_count <= 2) return;

    if (tier == COMPACT_TIER_1_MICRO) {
        // Strip trailing whitespace from the compactable window only
        for (size_t i = BELYA_CACHE_STABLE_PREFIX; i < agent->msg_count; i++) {
            if (agent->messages[i].content) {
                size_t clen = strlen(agent->messages[i].content);
                while (clen > 0 && (agent->messages[i].content[clen-1] == ' ' || 
                                    agent->messages[i].content[clen-1] == '\t' ||
                                    agent->messages[i].content[clen-1] == '\r' ||
                                    agent->messages[i].content[clen-1] == '\n')) {
                    agent->messages[i].content[--clen] = '\0';
                }
            }
        }
        belya_agent_log_timeline(agent, "compaction_tier_1", "Micro-pruned redundant whitespace across message context");
        return;
    }

    if (tier == COMPACT_TIER_2_TRUNCATE_TOOLS) {
        // Truncate older tool observations (> 3 turns ago) exceeding 1200 bytes
        size_t cutoff = agent->msg_count > 3 ? agent->msg_count - 3 : BELYA_CACHE_STABLE_PREFIX;
        for (size_t i = BELYA_CACHE_STABLE_PREFIX; i < cutoff; i++) {
            if (agent->messages[i].role && (strcmp(agent->messages[i].role, "tool") == 0 || agent->messages[i].tool_call_id != NULL)) {
                if (agent->messages[i].content && strlen(agent->messages[i].content) > 1200) {
                    char *old = agent->messages[i].content;
                    size_t old_len = strlen(old);
                    DynString tr = dyn_str_new();
                    dyn_str_append_len(&tr, old, 400);
                    dyn_str_appendf(&tr, "\n\n[... Truncated %zu bytes of older tool observation ...]\n\n", old_len - 800);
                    dyn_str_append(&tr, old + (old_len - 400));
                    agent->messages[i].content = tr.data;
                    free(old);
                }
            }
        }
        belya_agent_log_timeline(agent, "compaction_tier_2", "Truncated older tool observations exceeding 1200 bytes");
        return;
    }

    if (tier == COMPACT_TIER_3_MIDDLE_OUT) {
        belya_agent_compact_history_middle_out(agent, keep_recent > 0 ? keep_recent : 8);
        return;
    }

    if (tier == COMPACT_TIER_4_FTS5_EVICT) {
        // Archive evicted messages into SQLite FTS5 agent_memories before middle-out compaction
        size_t drop_end = (agent->msg_count > keep_recent) ? (agent->msg_count - keep_recent) : 2;
        for (size_t i = 2; i < drop_end; i++) {
            if (agent->messages[i].content && strlen(agent->messages[i].content) > 30) {
                char topic[128];
                snprintf(topic, sizeof(topic), "archived_turn_%zu_%s", i, agent->messages[i].role ? agent->messages[i].role : "turn");
                belya_agent_persist_memory(agent, topic, agent->messages[i].content);
            }
        }
        belya_agent_compact_history_middle_out(agent, keep_recent > 0 ? keep_recent : 6);
        belya_agent_log_timeline(agent, "compaction_tier_4", "FTS5 evicted intermediate turns to persistent memory");
        return;
    }

    if (tier == COMPACT_TIER_5_EMERGENCY) {
        // Emergency hard-ceiling compaction: distill entire history into single executive mission brief
        if (agent->msg_count <= 2) return;
        
        // Find root objective (message 1)
        char *root_obj_copy = xstrdup((agent->msg_count > 1 && agent->messages[1].content) ? agent->messages[1].content : "Continue ongoing mission");
        
        // Archive all intermediate messages
        if (agent->db) {
            sqlite3_exec(agent->db, "INSERT OR IGNORE INTO sessions (id, title) VALUES ('emergency', 'Emergency Compaction Archive');", 0, 0, 0);
            int base_idx = 0;
            sqlite3_stmt *cnt_stmt = NULL;
            if (sqlite3_prepare_v2(agent->db, "SELECT COALESCE(MAX(turn_idx), 0) FROM session_messages_archived WHERE session_id = 'emergency';", -1, &cnt_stmt, NULL) == SQLITE_OK) {
                if (sqlite3_step(cnt_stmt) == SQLITE_ROW) {
                    base_idx = sqlite3_column_int(cnt_stmt, 0);
                }
                sqlite3_finalize(cnt_stmt);
            }
            if (sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0) == SQLITE_OK) {
                sqlite3_stmt *stmt = NULL;
                const char *ins_sql = "INSERT INTO session_messages_archived (session_id, turn_idx, role, content, tool_calls_json) VALUES ('emergency', ?, ?, ?, ?);";
                bool arch_ok = true;
                if (sqlite3_prepare_v2(agent->db, ins_sql, -1, &stmt, NULL) == SQLITE_OK) {
                    for (size_t i = 1; i < agent->msg_count - 1; i++) {
                        sqlite3_bind_int(stmt, 1, base_idx + (int)i);
                        sqlite3_bind_text(stmt, 2, agent->messages[i].role ? agent->messages[i].role : "unknown", -1, SQLITE_STATIC);
                        sqlite3_bind_text(stmt, 3, agent->messages[i].content ? agent->messages[i].content : "", -1, SQLITE_STATIC);
                        sqlite3_bind_null(stmt, 4);
                        if (sqlite3_step(stmt) != SQLITE_DONE) arch_ok = false;
                        sqlite3_reset(stmt);
                    }
                    sqlite3_finalize(stmt);
                } else {
                    arch_ok = false;
                }
                if (arch_ok) {
                    sqlite3_exec(agent->db, "COMMIT;", 0, 0, 0);
                } else {
                    sqlite3_exec(agent->db, "ROLLBACK;", 0, 0, 0);
                }
            }
        }

        // Save last message
        BelyaMessage last_msg = agent->messages[agent->msg_count - 1];

        // Free messages from 1 to msg_count - 2
        for (size_t i = 1; i < agent->msg_count - 1; i++) {
            free_single_message(&agent->messages[i]);
        }

        // Message 1: Pinned Root Mission with Emergency Resume Note
        BelyaMessage resume_msg;
        memset(&resume_msg, 0, sizeof(resume_msg));
        resume_msg.role = xstrdup("user");
        DynString rds = dyn_str_new();
        dyn_str_appendf(&rds, "[ROOT OBJECTIVE & EMERGENCY COMPACTION BRIEF]\n%s\n\n[Context hard-ceiling reached; intermediate state archived losslessly in SQLite]", root_obj_copy);
        free(root_obj_copy);
        resume_msg.content = rds.data;

        agent->messages[1] = resume_msg;
        agent->messages[2] = last_msg;
        agent->msg_count = 3;

        belya_agent_log_timeline(agent, "compaction_tier_5", "Emergency hard-ceiling compaction performed");
        return;
    }
}

size_t belya_agent_total_tokens(const BelyaAgent *agent) {
    if (!agent) return 0;
    size_t total = 0;
    for (size_t i = 0; i < agent->msg_count; i++) {
        total += 4; // overhead per message
        if (agent->messages[i].content) {
            total += count_estimated_tokens(agent->messages[i].content);
        }
        if (agent->messages[i].tool_calls) {
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                if (agent->messages[i].tool_calls[k].arguments_json) {
                    total += count_estimated_tokens(agent->messages[i].tool_calls[k].arguments_json);
                }
            }
        }
    }
    for (size_t s = 0; s < agent->schema_count; s++) {
        total += 8; // schema envelope overhead
        if (agent->schemas[s].name) total += count_estimated_tokens(agent->schemas[s].name);
        if (agent->schemas[s].description) total += count_estimated_tokens(agent->schemas[s].description);
        if (agent->schemas[s].parameters_schema) {
            char *serialized = json_serialize(agent->schemas[s].parameters_schema);
            if (serialized) {
                total += count_estimated_tokens(serialized);
                free(serialized);
            }
        }
    }
    return total;
}

bool belya_agent_save_session(BelyaAgent *agent, const char *session_id, const char *title) {
    if (!agent || !agent->db || !session_id || strlen(session_id) == 0) return false;

    /* H5: batch the delete + all inserts in ONE transaction so a save does
       not write N WAL frames with N autocommits (the 1.3GB WAL root cause). */
    sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", 0, 0, 0);

    // Upsert session metadata
    sqlite3_stmt *stmt;
    const char *sess_sql = "INSERT INTO sessions (id, title, model, updated_at) VALUES (?, ?, ?, CURRENT_TIMESTAMP) "
                           "ON CONFLICT(id) DO UPDATE SET title = excluded.title, model = excluded.model, updated_at = CURRENT_TIMESTAMP;";
    if (sqlite3_prepare_v2(agent->db, sess_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, title ? title : session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, agent->gateway->model, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Delete existing session messages
    const char *del_sql = "DELETE FROM session_messages WHERE session_id = ?;";
    if (sqlite3_prepare_v2(agent->db, del_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // Insert current messages
    const char *ins_sql = "INSERT INTO session_messages (session_id, idx, role, content, tool_call_id, tool_calls_json) VALUES (?, ?, ?, ?, ?, ?);";
    for (size_t i = 0; i < agent->msg_count; i++) {
        if (sqlite3_prepare_v2(agent->db, ins_sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
            sqlite3_bind_int(stmt, 2, (int)i);
            sqlite3_bind_text(stmt, 3, agent->messages[i].role, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, agent->messages[i].content ? agent->messages[i].content : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 5, agent->messages[i].tool_call_id ? agent->messages[i].tool_call_id : "", -1, SQLITE_STATIC);

            char *tc_json = NULL;
            if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                JsonValue *arr = json_create_array();
                for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                    JsonValue *tc_obj = json_create_object();
                    json_obj_add(tc_obj, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                    json_obj_add(tc_obj, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                    json_obj_add(tc_obj, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                    json_arr_add(arr, tc_obj);
                }
                tc_json = json_serialize(arr);
                json_free(arr);
            }

            sqlite3_bind_text(stmt, 6, tc_json ? tc_json : "", -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (tc_json) free(tc_json);
        }
    }

    sqlite3_exec(agent->db, "COMMIT;", 0, 0, 0);

    char save_summary[256];
    snprintf(save_summary, sizeof(save_summary), "Session '%s' saved (%zu messages)", session_id, agent->msg_count);
    belya_agent_log_timeline(agent, "session_saved", save_summary);

    return true;
}

/* ---- session loading (shared by resume and --dump-prompt) ---- */

/* Convert one stored row into a BelyaMessage. 1 = ok, -1 = OOM/malformed. */
static int message_from_row(BelyaMessage *m, const char *role, const char *content,
                            const char *tool_call_id, const char *tool_calls_json) {
    memset(m, 0, sizeof(*m));
    m->role = xstrdup(role && *role ? role : "user");
    m->content = xstrdup(content ? content : "");
    if (!m->role || !m->content) return -1;
    if (tool_call_id && *tool_call_id) m->tool_call_id = xstrdup(tool_call_id);
    if (!tool_calls_json || !*tool_calls_json) return 1;

    JsonValue *arr = json_parse(tool_calls_json);
    if (!arr) return 1;
    if (arr->type == JSON_ARRAY && arr->u.array.count > 0) {
        m->tool_call_count = arr->u.array.count;
        m->tool_calls = calloc(m->tool_call_count, sizeof(ModelParsedToolCall));
        if (!m->tool_calls) {
            json_free(arr);
            return -1;
        }
        for (size_t k = 0; k < m->tool_call_count; k++) {
            JsonValue *tc = arr->u.array.items[k];
            const char *id = NULL, *name = NULL, *args = NULL;
            if (tc && tc->type == JSON_OBJECT) {
                id = json_obj_get_str(tc, "id");
                name = json_obj_get_str(tc, "name");
                args = json_obj_get_str(tc, "arguments");
            }
            m->tool_calls[k].id = xstrdup(id ? id : "");
            m->tool_calls[k].name = xstrdup(name ? name : "");
            m->tool_calls[k].arguments_json = xstrdup(args ? args : "{}");
        }
    }
    json_free(arr);
    return 1;
}

static void free_message_array(BelyaMessage *msgs, size_t count) {
    for (size_t i = 0; i < count; i++) free_single_message(&msgs[i]);
    free(msgs);
}

/* Install freshly loaded history, keeping the system prompt of THIS process:
   a resumed conversation must not resurrect the prompt it was created with, or
   a prompt fix never reaches an existing chat (dump mode relies on the same
   rule: it compares today's prompt against yesterday's transcript). */
static void swap_in_loaded_messages(BelyaAgent *agent, BelyaMessage *loaded, size_t count, size_t cap) {
    char *current_system = NULL;
    if (agent->msg_count > 0 && agent->messages[0].role &&
        strcmp(agent->messages[0].role, "system") == 0 &&
        agent->messages[0].content) {
        current_system = xstrdup(agent->messages[0].content);
    }

    for (size_t i = 0; i < agent->msg_count; i++) free_single_message(&agent->messages[i]);
    free(agent->messages);

    agent->messages = loaded;
    agent->msg_count = count;
    agent->msg_cap = cap;

    if (current_system) {
        if (agent->msg_count > 0 && agent->messages[0].role &&
            strcmp(agent->messages[0].role, "system") == 0) {
            free(agent->messages[0].content);
            agent->messages[0].content = current_system;
        } else {
            free(current_system);
        }
    }
}

/* Read rows through `sql` (column order: ord, role, content, tool_call_id,
   tool_calls_json) and install them. max_user_turns > 0 keeps the history
   through the Nth user row inclusive and drops everything after it. */
static bool load_session_rows(BelyaAgent *agent, sqlite3 *db, const char *sql,
                              const char *session_id, size_t max_user_turns) {
    if (!agent || !db || !session_id || !sql) return false;

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);

    size_t count = 0;
    size_t cap = 32;
    size_t user_seen = 0;
    BelyaMessage *loaded = calloc(cap, sizeof(BelyaMessage));
    if (!loaded) { sqlite3_finalize(stmt); return false; }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *role = (const char *)sqlite3_column_text(stmt, 1);
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0) {
            if (user_seen >= max_user_turns) break;   /* past the requested turn */
            user_seen++;
        }
        if (count >= cap) {
            size_t ncap = cap * 2;
            BelyaMessage *more = realloc(loaded, sizeof(BelyaMessage) * ncap);
            if (!more) {
                free_message_array(loaded, count);
                sqlite3_finalize(stmt);
                return false;
            }
            loaded = more;
            cap = ncap;
        }
        if (message_from_row(&loaded[count],
                             role,
                             (const char *)sqlite3_column_text(stmt, 2),
                             (const char *)sqlite3_column_text(stmt, 3),
                             (const char *)sqlite3_column_text(stmt, 4)) != 1) {
            free_message_array(loaded, count + 1);
            sqlite3_finalize(stmt);
            return false;
        }
        count++;
        /* The prompt for turn N ends on its user message: stop there. */
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0 &&
            user_seen >= max_user_turns) break;
    }
    sqlite3_finalize(stmt);

    if (count == 0) {
        free(loaded);
        return false;
    }

    swap_in_loaded_messages(agent, loaded, count, cap);
    return true;
}

bool belya_agent_load_session_db(BelyaAgent *agent, sqlite3 *db, const char *session_id,
                                 size_t max_user_turns) {
    static const char *sql_live =
        "SELECT idx, role, content, tool_call_id, tool_calls_json FROM session_messages "
        "WHERE session_id = ? ORDER BY idx ASC;";
    if (load_session_rows(agent, db, sql_live, session_id, max_user_turns)) return true;

    /* Compaction moves turns here; a replay corpus has to see them. */
    static const char *sql_archived =
        "SELECT turn_idx, role, content, NULL, tool_calls_json FROM session_messages_archived "
        "WHERE session_id = ? ORDER BY turn_idx ASC, id ASC;";
    return load_session_rows(agent, db, sql_archived, session_id, max_user_turns);
}

bool belya_agent_load_session(BelyaAgent *agent, const char *session_id) {
    if (!agent || !agent->db || !session_id) return false;
    if (!belya_agent_load_session_db(agent, agent->db, session_id, 0)) return false;

    if (!agent->prompt_dump_mode) {
        char load_summary[256];
        snprintf(load_summary, sizeof(load_summary), "Session '%s' restored (%zu messages)",
                 session_id, agent->msg_count);
        belya_agent_log_timeline(agent, "session_loaded", load_summary);
    }
    return true;
}

bool belya_agent_load_messages_json(BelyaAgent *agent, const char *path, size_t max_user_turns) {
    if (!agent || !path) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0 || sz > (64 * 1024 * 1024)) { fclose(f); return false; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return false; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';

    JsonValue *root = json_parse(buf);
    free(buf);
    if (!root || root->type != JSON_ARRAY || root->u.array.count == 0) {
        if (root) json_free(root);
        return false;
    }

    size_t count = 0, cap = root->u.array.count + 1;
    size_t user_seen = 0;
    BelyaMessage *loaded = calloc(cap, sizeof(BelyaMessage));
    if (!loaded) { json_free(root); return false; }

    for (size_t i = 0; i < root->u.array.count; i++) {
        JsonValue *row = root->u.array.items[i];
        if (!row || row->type != JSON_OBJECT) continue;
        const char *role = json_obj_get_str(row, "role");
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0) {
            if (user_seen >= max_user_turns) break;
            user_seen++;
        }
        const char *content = json_obj_get_str(row, "content");
        const char *tool_call_id = json_obj_get_str(row, "tool_call_id");
        JsonValue *tcs = json_obj_get(row, "tool_calls");
        char *tcs_json = (tcs && tcs->type == JSON_ARRAY) ? json_serialize(tcs) : NULL;
        if (message_from_row(&loaded[count], role, content, tool_call_id, tcs_json) != 1) {
            free(tcs_json);
            free_message_array(loaded, count + 1);
            json_free(root);
            return false;
        }
        free(tcs_json);
        count++;
        if (max_user_turns > 0 && role && strcmp(role, "user") == 0 &&
            user_seen >= max_user_turns) break;
    }
    json_free(root);

    if (count == 0) { free(loaded); return false; }
    swap_in_loaded_messages(agent, loaded, count, cap);
    return true;
}

int belya_agent_session_channel(sqlite3 *db, const char *session_id) {
    if (!db || !session_id) return -1;
    static const char *sqls[2] = {
        "SELECT content FROM session_messages WHERE session_id = ? AND role = 'system' ORDER BY idx ASC LIMIT 1;",
        "SELECT content FROM session_messages_archived WHERE session_id = ? AND role = 'system' ORDER BY turn_idx ASC, id ASC LIMIT 1;"
    };
    for (int s = 0; s < 2; s++) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sqls[s], -1, &stmt, NULL) != SQLITE_OK) continue;
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        int verdict = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *content = (const char *)sqlite3_column_text(stmt, 0);
            verdict = (content && strstr(content, "Channel Contract (Telegram)") != NULL) ? 1 : 0;
        }
        sqlite3_finalize(stmt);
        if (verdict >= 0) return verdict;
    }
    return -1;
}

char *belya_agent_list_sessions(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Session store not active.");

    sqlite3_stmt *stmt;
    const char *sql = "SELECT s.id, s.title, s.model, s.updated_at, COUNT(m.id) "
                      "FROM sessions s LEFT JOIN session_messages m ON s.id = m.session_id "
                      "GROUP BY s.id ORDER BY s.updated_at DESC LIMIT 15;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query sessions table.");
    }

    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Saved Sessions ===\n");
    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(stmt, 0);
        const char *title = (const char *)sqlite3_column_text(stmt, 1);
        const char *model = (const char *)sqlite3_column_text(stmt, 2);
        const char *updated = (const char *)sqlite3_column_text(stmt, 3);
        int msgs = sqlite3_column_int(stmt, 4);

        dyn_str_appendf(&ds, "• [%s] \"%s\" (%d msgs) | Model: %s | Saved: %s\n",
            id ? id : "", title ? title : "", msgs, model ? model : "", updated ? updated : "");
        count++;
    }
    sqlite3_finalize(stmt);

    if (count == 0) dyn_str_append(&ds, "No saved sessions found. Use /save <session_id> to checkpoint.");
    return ds.data;
}

char *belya_agent_reflect_and_distill(BelyaAgent *agent) {
    if (!agent || agent->msg_count <= 2) {
        return xstrdup("Not enough conversation turns to distill a reusable skill.");
    }

    DynString skill = dyn_str_new();
    dyn_str_append(&skill, "Distilled Workflow Trajectory:\n");
    int tool_uses = 0;

    for (size_t i = 1; i < agent->msg_count; i++) {
        if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                dyn_str_appendf(&skill, "Step: Tool %s with arguments: %s\n",
                    agent->messages[i].tool_calls[k].name,
                    agent->messages[i].tool_calls[k].arguments_json);
                tool_uses++;
            }
        }
    }

    if (tool_uses == 0) {
        dyn_str_free(&skill);
        return xstrdup("No tool actions detected in recent turns to distill.");
    }

    char topic[128];
    snprintf(topic, sizeof(topic), "Skill (%s)", agent->messages[1].content ? agent->messages[1].content : "workflow");
    if (strlen(topic) > 60) {
        topic[57] = '.'; topic[58] = '.'; topic[59] = '.'; topic[60] = '\0';
    }

    // Auto-generate clean slug name for disk persistence into skills/<slug>/SKILL.md
    char slug[64] = "auto_";
    size_t s_idx = 5;
    const char *raw_prompt = (agent->messages[1].content) ? agent->messages[1].content : "workflow";
    for (size_t p = 0; raw_prompt[p] && s_idx < sizeof(slug) - 1; p++) {
        char ch = raw_prompt[p];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            slug[s_idx++] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        } else if (s_idx > 5 && slug[s_idx - 1] != '_') {
            slug[s_idx++] = '_';
        }
    }
    while (s_idx > 5 && slug[s_idx - 1] == '_') s_idx--;
    slug[s_idx] = '\0';
    if (s_idx <= 5) {
        snprintf(slug, sizeof(slug), "auto_skill_%ld", (long)time(NULL));
    }

    // Closed-Loop Evolution: Save and mirror to skills/<slug>/SKILL.md (for persistent DBs)
    belya_agent_save_skill(agent, slug, raw_prompt, topic, skill.data);

    belya_agent_persist_memory(agent, topic, skill.data);
    dyn_str_free(&skill);

    belya_agent_log_timeline(agent, "skill_distilled", topic);

    DynString res = dyn_str_new();
    dyn_str_appendf(&res, "Successfully distilled and indexed skill into SQLite FTS5 memory under topic: '%s'", topic);
    return res.data;
}

bool belya_agent_save_skill(BelyaAgent *agent, const char *name, const char *trigger, const char *desc, const char *instructions) {
    if (!agent || !agent->db || !name || !instructions) return false;
    const char *trig = (trigger && strlen(trigger) > 0) ? trigger : name;
    const char *description = (desc && strlen(desc) > 0) ? desc : name;

    DynString content = dyn_str_new();
    dyn_str_appendf(&content, "Description: %s\nInstructions:\n%s", description, instructions);

    belya_agent_persist_memory_scoped(agent, name, content.data, "skills", trig);
    dyn_str_free(&content);

    // File-first disk mirroring: persist to skills/<name>/SKILL.md (only for persistent databases)
    if (agent->db_path[0] && strncmp(agent->db_path, "test_", 5) != 0 && strcmp(agent->db_path, ":memory:") != 0) {
        char skill_dir[256];
        snprintf(skill_dir, sizeof(skill_dir), "skills/%s", name);
        mkdir("skills", 0755);
        mkdir(skill_dir, 0755);
        char skill_file[512];
        snprintf(skill_file, sizeof(skill_file), "skills/%s/SKILL.md", name);
        if (access(skill_file, F_OK) != 0) {
            FILE *sf = fopen(skill_file, "w");
            if (sf) {
                fprintf(sf, "---\nname: %s\ndescription: %s\ntriggers: [%s]\n---\n\n%s\n",
                        name, description, trig, instructions);
                fclose(sf);
            }
        }
    }

    char summary[256];
    snprintf(summary, sizeof(summary), "Skill saved: %s (Trigger: %s)", name, trig);
    belya_agent_log_timeline(agent, "skill_saved", summary);
    return true;
}

size_t belya_agent_load_disk_skills(BelyaAgent *agent, const char *skills_dir) {
    if (!agent || !agent->db) return 0;
    const char *dir_path = (skills_dir && strlen(skills_dir) > 0) ? skills_dir : "skills";
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    struct dirent *entry;
    size_t loaded = 0;

    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (strcasecmp(entry->d_name, "README.md") == 0) continue;

        char skill_md_path[512];
        struct stat st;

        snprintf(skill_md_path, sizeof(skill_md_path), "%s/%s/SKILL.md", dir_path, entry->d_name);
        if (stat(skill_md_path, &st) != 0) {
            snprintf(skill_md_path, sizeof(skill_md_path), "%s/%s", dir_path, entry->d_name);
            if (stat(skill_md_path, &st) != 0 || !strstr(entry->d_name, ".md")) {
                continue;
            }
        }

        FILE *f = fopen(skill_md_path, "r");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 500000) {
            fclose(f);
            continue;
        }

        char *buf = malloc((size_t)sz + 1);
        if (!buf) {
            fclose(f);
            continue;
        }
        size_t nread = fread(buf, 1, (size_t)sz, f);
        buf[nread] = '\0';
        fclose(f);

        Frontmatter *fm = frontmatter_parse(buf);
        if (fm) {
            const char *name = frontmatter_get_scalar(fm, "name");
            if (!name) name = entry->d_name;

            const char *desc = frontmatter_get_scalar(fm, "description");
            if (!desc) desc = name;

            char *trigs = frontmatter_get_list_as_string(fm, "triggers", ", ");
            const char *trig_str = trigs ? trigs : frontmatter_get_scalar(fm, "triggers");
            if (!trig_str) trig_str = name;

            const char *instructions = fm->body ? fm->body : buf;

            if (belya_agent_save_skill(agent, name, trig_str, desc, instructions)) {
                loaded++;
            }

            if (trigs) free(trigs);
            frontmatter_free(fm);
        } else {
            if (belya_agent_save_skill(agent, entry->d_name, entry->d_name, entry->d_name, buf)) {
                loaded++;
            }
        }
        free(buf);
    }
    closedir(d);
    return loaded;
}

size_t belya_agent_load_rule_packs(BelyaAgent *agent, const char *rules_dir, DynString *out_rules) {
    (void)agent;
    if (!out_rules) return 0;
    const char *dir_path = (rules_dir && strlen(rules_dir) > 0) ? rules_dir : "rules";
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    struct dirent *cat_entry;
    size_t loaded = 0;

    bool has_c = (access("Makefile", F_OK) == 0 || access("CMakeLists.txt", F_OK) == 0 ||
                  access("main.c", F_OK) == 0 || access("belya_agent.c", F_OK) == 0);
    bool has_python = (access("requirements.txt", F_OK) == 0 || access("setup.py", F_OK) == 0 ||
                       access("pyproject.toml", F_OK) == 0);
    bool has_git = (access(".git", F_OK) == 0);

    while ((cat_entry = readdir(d)) != NULL) {
        if (strcmp(cat_entry->d_name, ".") == 0 || strcmp(cat_entry->d_name, "..") == 0) continue;

        char cat_path[512];
        snprintf(cat_path, sizeof(cat_path), "%s/%s", dir_path, cat_entry->d_name);

        struct stat st;
        if (stat(cat_path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        const char *category = cat_entry->d_name;

        bool active = false;
        if (strcmp(category, "common") == 0 || strcmp(category, "general") == 0) active = true;
        else if (strcmp(category, "c") == 0 && has_c) active = true;
        else if (strcmp(category, "python") == 0 && has_python) active = true;
        else if (strcmp(category, "security") == 0) active = true;
        else if (strcmp(category, "git") == 0 && has_git) active = true;

        if (!active) continue;

        DIR *sub = opendir(cat_path);
        if (!sub) continue;

        struct dirent *rule_file;
        while ((rule_file = readdir(sub)) != NULL) {
            if (rule_file->d_name[0] == '.') continue;
            if (!strstr(rule_file->d_name, ".md")) continue;

            char full_rule_path[1024];
            snprintf(full_rule_path, sizeof(full_rule_path), "%s/%s", cat_path, rule_file->d_name);

            FILE *rf = fopen(full_rule_path, "r");
            if (!rf) continue;

            fseek(rf, 0, SEEK_END);
            long rsz = ftell(rf);
            fseek(rf, 0, SEEK_SET);

            if (rsz <= 0 || rsz > 200000) {
                fclose(rf);
                continue;
            }

            char *rbuf = malloc((size_t)rsz + 1);
            if (!rbuf) {
                fclose(rf);
                continue;
            }
            size_t rread = fread(rbuf, 1, (size_t)rsz, rf);
            rbuf[rread] = '\0';
            fclose(rf);

            Frontmatter *rfm = frontmatter_parse(rbuf);
            const char *rule_body = (rfm && rfm->body) ? rfm->body : rbuf;

            dyn_str_appendf(out_rules, "\n\n=== Composable Rule Pack: %s/%s ===\n%s",
                            category, rule_file->d_name, rule_body);
            loaded++;

            if (rfm) frontmatter_free(rfm);
            free(rbuf);
        }
        closedir(sub);
    }
    closedir(d);
    return loaded;
}

char *belya_agent_search_skills(BelyaAgent *agent, const char *query) {
    if (!agent || !agent->db) return xstrdup("Memory database not active.");
    DynString ds = dyn_str_new();
    sqlite3_stmt *stmt;
    const char *sql = "SELECT topic, room, content, salience, access_count FROM agent_memory "
                      "WHERE wing = 'skills' AND (topic LIKE ? OR room LIKE ? OR content LIKE ?) "
                      "ORDER BY salience DESC LIMIT 10;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        char pat[256];
        snprintf(pat, sizeof(pat), "%%%s%%", query ? query : "");
        sqlite3_bind_text(stmt, 1, pat, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, pat, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, pat, -1, SQLITE_STATIC);

        dyn_str_append(&ds, "=== Reusable Agent Skills ===\n");
        size_t count = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(stmt, 0);
            const char *trig = (const char *)sqlite3_column_text(stmt, 1);
            const char *content = (const char *)sqlite3_column_text(stmt, 2);
            double sal = sqlite3_column_double(stmt, 3);
            int hits = sqlite3_column_int(stmt, 4);

            dyn_str_appendf(&ds, "\n### Skill: %s [Trigger: %s | Salience: %.1f | Uses: %d]\n%s\n",
                name ? name : "", trig ? trig : "", sal, hits, content ? content : "");
            count++;
        }
        sqlite3_finalize(stmt);
        if (count == 0) dyn_str_append(&ds, "No matching skills found in procedural memory.");
    }
    return ds.data;
}

char *belya_agent_get_skills_manifest(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    sqlite3_stmt *stmt;
    const char *sql = "SELECT topic, room, content FROM agent_memory WHERE wing = 'skills' ORDER BY salience DESC, access_count DESC LIMIT 20;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;

    DynString ds = dyn_str_new();
    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *trig = (const char *)sqlite3_column_text(stmt, 1);
        const char *content = (const char *)sqlite3_column_text(stmt, 2);

        char short_desc[128] = "Reusable procedural skill";
        if (content) {
            const char *d_start = strstr(content, "Description: ");
            if (d_start) {
                d_start += strlen("Description: ");
                const char *nl = strchr(d_start, '\n');
                size_t dlen = nl ? (size_t)(nl - d_start) : strlen(d_start);
                if (dlen > sizeof(short_desc) - 1) dlen = sizeof(short_desc) - 1;
                memcpy(short_desc, d_start, dlen);
                short_desc[dlen] = '\0';
            }
        }
        dyn_str_appendf(&ds, "- %s (Trigger: %s): %s\n", name ? name : "", trig ? trig : "", short_desc);
        count++;
    }
    sqlite3_finalize(stmt);
    if (count == 0) {
        dyn_str_free(&ds);
        return NULL;
    }
    return ds.data;
}

char *belya_agent_match_skill_for_prompt(BelyaAgent *agent, const char *user_prompt) {
    if (!agent || !agent->db || !user_prompt || strlen(user_prompt) == 0) return NULL;
    sqlite3_stmt *stmt;
    const char *sql = "SELECT id, topic, room, content FROM agent_memory WHERE wing = 'skills' ORDER BY salience DESC;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;

    char *matched_content = NULL;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int mid = sqlite3_column_int(stmt, 0);
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        const char *trig = (const char *)sqlite3_column_text(stmt, 2);
        const char *content = (const char *)sqlite3_column_text(stmt, 3);

        bool matches = false;
        if (trig && strlen(trig) > 0) {
            char *trig_copy = xstrdup(trig);
            if (trig_copy) {
                char *token_ctx = NULL;
                char *tok = strtok_r(trig_copy, ",;", &token_ctx);
                while (tok) {
                    while (*tok == ' ' || *tok == '\t') tok++;
                    char *tend = tok + strlen(tok) - 1;
                    while (tend >= tok && isspace((unsigned char)*tend)) {
                        *tend = '\0';
                        tend--;
                    }
                    if (strlen(tok) > 0 && contains_case_insensitive(user_prompt, tok)) {
                        matches = true;
                        break;
                    }
                    tok = strtok_r(NULL, ",;", &token_ctx);
                }
                free(trig_copy);
            }
        }
        if (!matches && name && strlen(name) > 0 && contains_case_insensitive(user_prompt, name)) {
            matches = true;
        }

        if (matches && content) {
            matched_content = xstrdup(content);
            // Boost salience and access count
            sqlite3_stmt *up_stmt;
            const char *up_sql = "UPDATE agent_memory SET access_count = access_count + 1, "
                                 "salience = MIN(salience + 0.2, 5.0), last_accessed_at = CURRENT_TIMESTAMP WHERE id = ?;";
            if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up_stmt, NULL) == SQLITE_OK) {
                sqlite3_bind_int(up_stmt, 1, mid);
                sqlite3_step(up_stmt);
                sqlite3_finalize(up_stmt);
            }
            break;
        }
    }
    sqlite3_finalize(stmt);
    return matched_content;
}

// ==================== Belya Agency Declarative Manifests & Dynamic Routing ====================

bool belya_agent_save_manifest(BelyaAgent *agent, const char *name, const char *role, const char *tools, const char *model, int max_turns, const char *instructions) {
    if (!agent || !agent->db || !name || !role || !tools || !instructions) return false;

    const char *mdl = (model && strlen(model) > 0) ? model : "inherit";
    int turns = max_turns > 0 ? max_turns : 5;

    sqlite3_stmt *stmt = NULL;
    const char *sql = "INSERT INTO agent_manifests (name, role, tools, model, max_turns, instructions) "
                      "VALUES (?, ?, ?, ?, ?, ?) "
                      "ON CONFLICT(name) DO UPDATE SET "
                      "role=excluded.role, tools=excluded.tools, model=excluded.model, "
                      "max_turns=excluded.max_turns, instructions=excluded.instructions, created_at=CURRENT_TIMESTAMP;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;

    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, role, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, tools, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, mdl, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 5, turns);
    sqlite3_bind_text(stmt, 6, instructions, -1, SQLITE_STATIC);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) return false;

    // Ingest into FTS5 index if active
    if (agent->has_fts5) {
        const char *del_fts = "DELETE FROM agent_manifests_fts WHERE name = ?;";
        if (sqlite3_prepare_v2(agent->db, del_fts, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        const char *ins_fts = "INSERT INTO agent_manifests_fts (name, role, instructions, tools) VALUES (?, ?, ?, ?);";
        if (sqlite3_prepare_v2(agent->db, ins_fts, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, role, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, instructions, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 4, tools, -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }
    return true;
}

size_t belya_agent_load_manifests(BelyaAgent *agent, const char *agents_dir) {
    if (!agent || !agent->db) return 0;
    const char *dir_path = (agents_dir && strlen(agents_dir) > 0) ? agents_dir : "agents";
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    struct dirent *entry;
    size_t loaded = 0;

    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (strcasecmp(entry->d_name, "README.md") == 0) continue;
        const char *dot = strrchr(entry->d_name, '.');
        if (!dot || strcmp(dot, ".md") != 0) continue;

        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name);

        FILE *f = fopen(path, "r");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 500000) {
            fclose(f);
            continue;
        }

        char *buf = malloc((size_t)sz + 1);
        if (!buf) {
            fclose(f);
            continue;
        }
        size_t nread = fread(buf, 1, (size_t)sz, f);
        buf[nread] = '\0';
        fclose(f);

        Frontmatter *fm = frontmatter_parse(buf);
        if (fm) {
            const char *name = frontmatter_get_scalar(fm, "name");
            char temp_name[256];
            if (!name) {
                snprintf(temp_name, sizeof(temp_name), "%s", entry->d_name);
                char *dot_in_name = strrchr(temp_name, '.');
                if (dot_in_name) *dot_in_name = '\0';
                name = temp_name;
            }

            const char *role = frontmatter_get_scalar(fm, "role");
            if (!role) role = name;

            char *tools_list_str = frontmatter_get_list_as_string(fm, "tools", ",");
            const char *tools_str = tools_list_str ? tools_list_str : frontmatter_get_scalar(fm, "tools");
            if (!tools_str) tools_str = "read_file";

            const char *model = frontmatter_get_scalar(fm, "model");
            if (!model) model = "inherit";

            const char *turns_str = frontmatter_get_scalar(fm, "max_turns");
            int max_turns = (turns_str && atoi(turns_str) > 0) ? atoi(turns_str) : 5;

            const char *instructions = fm->body ? fm->body : "";

            if (belya_agent_save_manifest(agent, name, role, tools_str, model, max_turns, instructions)) {
                loaded++;
            }

            if (tools_list_str) free(tools_list_str);
            frontmatter_free(fm);
        }
        free(buf);
    }
    closedir(d);
    if (agent->has_fts5) {
        sqlite3_exec(agent->db, "INSERT INTO agent_manifests_fts(agent_manifests_fts) VALUES('rebuild');", NULL, NULL, NULL);
    }
    return loaded;
}

/* Serialises concurrent SQLite operations across threads.
   Using a recursive mutex allows nested operations without deadlocks. */
static pthread_mutex_t g_subagent_write_lock;
static pthread_once_t g_subagent_lock_once = PTHREAD_ONCE_INIT;

static void subagent_lock_init_once(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_subagent_write_lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void subagent_lock(void) {
    pthread_once(&g_subagent_lock_once, subagent_lock_init_once);
    pthread_mutex_lock(&g_subagent_write_lock);
}

static void subagent_unlock(void) {
    pthread_mutex_unlock(&g_subagent_write_lock);
}

BelyaAgentManifest *belya_agent_get_manifest(BelyaAgent *agent, const char *name) {
    if (!agent || !agent->db || !name) return NULL;
    subagent_lock();
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name, role, tools, model, max_turns, instructions FROM agent_manifests WHERE name = ? LIMIT 1;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        subagent_unlock();
        return NULL;
    }
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        subagent_unlock();
        return NULL;
    }

    BelyaAgentManifest *m = calloc(1, sizeof(BelyaAgentManifest));
    if (!m) {
        sqlite3_finalize(stmt);
        subagent_unlock();
        return NULL;
    }

    const char *c_name = (const char *)sqlite3_column_text(stmt, 0);
    const char *c_role = (const char *)sqlite3_column_text(stmt, 1);
    const char *c_tools = (const char *)sqlite3_column_text(stmt, 2);
    const char *c_model = (const char *)sqlite3_column_text(stmt, 3);
    int c_turns = sqlite3_column_int(stmt, 4);
    const char *c_inst = (const char *)sqlite3_column_text(stmt, 5);

    m->name = xstrdup(c_name ? c_name : "");
    m->role = xstrdup(c_role ? c_role : "");
    m->tools = xstrdup(c_tools ? c_tools : "");
    m->model = xstrdup(c_model ? c_model : "inherit");
    m->max_turns = c_turns > 0 ? c_turns : 5;
    m->instructions = xstrdup(c_inst ? c_inst : "");

    if (!m->name || !m->role || !m->tools || !m->model || !m->instructions) {
        belya_agent_manifest_free(m);
        sqlite3_finalize(stmt);
        subagent_unlock();
        return NULL;
    }

    sqlite3_finalize(stmt);
    subagent_unlock();
    return m;
}

BelyaAgentManifest *belya_agent_route_manifest(BelyaAgent *agent, const char *query) {
    if (!agent || !agent->db || !query || strlen(query) == 0) return NULL;
    subagent_lock();

    // 1. Direct name lookup
    BelyaAgentManifest *direct = belya_agent_get_manifest(agent, query);
    if (direct) {
        subagent_unlock();
        return direct;
    }

    // 2. FTS5 ranked dynamic routing
    if (agent->has_fts5) {
        sqlite3_stmt *stmt = NULL;
        const char *fts_sql = "SELECT name FROM agent_manifests_fts WHERE agent_manifests_fts MATCH ? ORDER BY rank LIMIT 1;";
        if (sqlite3_prepare_v2(agent->db, fts_sql, -1, &stmt, NULL) == SQLITE_OK) {
            DynString clean_q = dyn_str_new();
            for (const char *p = query; *p; p++) {
                if (isalnum((unsigned char)*p) || *p == ' ') dyn_str_append_len(&clean_q, p, 1);
            }
            if (clean_q.len > 0) {
                sqlite3_bind_text(stmt, 1, clean_q.data, -1, SQLITE_STATIC);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    const char *matched_name = (const char *)sqlite3_column_text(stmt, 0);
                    if (matched_name) {
                        BelyaAgentManifest *m = belya_agent_get_manifest(agent, matched_name);
                        sqlite3_finalize(stmt);
                        dyn_str_free(&clean_q);
                        subagent_unlock();
                        return m;
                    }
                }
            }
            dyn_str_free(&clean_q);
            sqlite3_finalize(stmt);
        }
    }

    // 3. Fallback: Substring match across name, role, and instructions
    sqlite3_stmt *stmt = NULL;
    const char *like_sql = "SELECT name FROM agent_manifests WHERE ? LIKE '%' || name || '%' OR role LIKE '%' || ? || '%' LIMIT 1;";
    if (sqlite3_prepare_v2(agent->db, like_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, query, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, query, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *matched_name = (const char *)sqlite3_column_text(stmt, 0);
            if (matched_name) {
                BelyaAgentManifest *m = belya_agent_get_manifest(agent, matched_name);
                sqlite3_finalize(stmt);
                subagent_unlock();
                return m;
            }
        }
        sqlite3_finalize(stmt);
    }

    subagent_unlock();
    return NULL;
}

void belya_agent_manifest_free(BelyaAgentManifest *m) {
    if (!m) return;
    if (m->name) free(m->name);
    if (m->role) free(m->role);
    if (m->tools) free(m->tools);
    if (m->model) free(m->model);
    if (m->instructions) free(m->instructions);
    free(m);
}

char *belya_agent_list_manifests(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    subagent_lock();
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name, role, tools, max_turns FROM agent_manifests ORDER BY name ASC;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        subagent_unlock();
        return NULL;
    }

    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "Registered Belya Agency Subagents:\n");
    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        count++;
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *role = (const char *)sqlite3_column_text(stmt, 1);
        const char *tools = (const char *)sqlite3_column_text(stmt, 2);
        int turns = sqlite3_column_int(stmt, 3);
        dyn_str_appendf(&ds, "  • [%s] %s (Turns: %d, Tools: %s)\n", name ? name : "", role ? role : "", turns, tools ? tools : "");
    }
    sqlite3_finalize(stmt);
    subagent_unlock();

    if (count == 0) {
        dyn_str_append(&ds, "  (No agent manifests registered)\n");
    }
    return ds.data;
}

// ==================== End Belya Agency Declarative Manifests ====================

// ==================== Phase 3: Relational Task Board, Cron Engine & Dream Sweep ====================

int64_t belya_agent_task_create(BelyaAgent *agent, const char *subject, const char *description, const char *dependencies, const char *assigned_agent) {
    if (!agent || !agent->db || !subject || strlen(subject) == 0) return -1;
    const char *sql = "INSERT INTO agent_tasks (subject, description, status, dependencies, assigned_agent, updated_at) "
                      "VALUES (?, ?, 'pending', ?, ?, CURRENT_TIMESTAMP);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, subject, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, description ? description : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, dependencies ? dependencies : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, assigned_agent ? assigned_agent : "Belya", -1, SQLITE_STATIC);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return -1;
    int64_t tid = (int64_t)sqlite3_last_insert_rowid(agent->db);
    belya_agent_log_timeline(agent, "task_created", subject);
    return tid;
}

bool belya_agent_task_update(BelyaAgent *agent, int64_t task_id, const char *status, const char *description) {
    if (!agent || !agent->db || task_id <= 0) return false;
    if (status) {
        if (strcmp(status, "pending") != 0 && strcmp(status, "in_progress") != 0 &&
            strcmp(status, "completed") != 0 && strcmp(status, "failed") != 0 &&
            strcmp(status, "blocked") != 0) {
            return false;
        }
    }
    sqlite3_stmt *stmt = NULL;
    if (description && status) {
        const char *sql = "UPDATE agent_tasks SET status = ?, description = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, description, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 3, task_id);
    } else if (status) {
        const char *sql = "UPDATE agent_tasks SET status = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, task_id);
    } else if (description) {
        const char *sql = "UPDATE agent_tasks SET description = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
        sqlite3_bind_text(stmt, 1, description, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, task_id);
    } else {
        return false;
    }
    int rc = sqlite3_step(stmt);
    /* An UPDATE that matches no row still reports SQLITE_DONE. Treating DONE as
       success told the caller "Task #N updated" (and logged it) for a task that
       does not exist; the row count is the only proof anything changed. */
    int changed = (rc == SQLITE_DONE) ? sqlite3_changes(agent->db) : 0;
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE && changed > 0) {
        char sum[128];
        snprintf(sum, sizeof(sum), "Task #%lld updated: status=%s", (long long)task_id, status ? status : "same");
        belya_agent_log_timeline(agent, "task_updated", sum);
        return true;
    }
    return false;
}

char *belya_agent_task_list(BelyaAgent *agent, const char *status_filter) {
    if (!agent || !agent->db) return xstrdup("Task database not initialized.");
    DynString ds = dyn_str_new();
    sqlite3_stmt *stmt = NULL;
    bool filter = (status_filter && strlen(status_filter) > 0 && strcmp(status_filter, "all") != 0);
    const char *sql = filter ?
        "SELECT id, subject, status, assigned_agent, dependencies FROM agent_tasks WHERE status = ? ORDER BY id ASC;" :
        "SELECT id, subject, status, assigned_agent, dependencies FROM agent_tasks ORDER BY id ASC;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query tasks.");
    }
    if (filter) {
        sqlite3_bind_text(stmt, 1, status_filter, -1, SQLITE_STATIC);
    }
    dyn_str_append(&ds, "=== Active Task Board ===\n");
    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        count++;
        int64_t tid = sqlite3_column_int64(stmt, 0);
        const char *subj = (const char *)sqlite3_column_text(stmt, 1);
        const char *st = (const char *)sqlite3_column_text(stmt, 2);
        const char *asgn = (const char *)sqlite3_column_text(stmt, 3);
        const char *deps = (const char *)sqlite3_column_text(stmt, 4);
        dyn_str_appendf(&ds, "[#%lld] [%s] %s | Assigned: %s | Deps: %s\n",
            (long long)tid, st ? st : "pending", subj ? subj : "", asgn ? asgn : "unassigned",
            (deps && strlen(deps) > 0) ? deps : "none");
    }
    sqlite3_finalize(stmt);
    if (count == 0) {
        dyn_str_append(&ds, "No tasks found.\n");
    }
    return ds.data;
}

char *belya_agent_task_get(BelyaAgent *agent, int64_t task_id) {
    if (!agent || !agent->db || task_id <= 0) return xstrdup("Invalid task ID.");
    const char *sql = "SELECT id, subject, description, status, dependencies, assigned_agent, created_at, updated_at "
                      "FROM agent_tasks WHERE id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return xstrdup("Database query failed.");
    sqlite3_bind_int64(stmt, 1, task_id);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return xstrdup("Task not found.");
    }
    DynString ds = dyn_str_new();
    dyn_str_appendf(&ds, "Task #%lld:\n", (long long)sqlite3_column_int64(stmt, 0));
    dyn_str_appendf(&ds, "  Subject:      %s\n", sqlite3_column_text(stmt, 1) ? (const char *)sqlite3_column_text(stmt, 1) : "");
    dyn_str_appendf(&ds, "  Status:       %s\n", sqlite3_column_text(stmt, 3) ? (const char *)sqlite3_column_text(stmt, 3) : "pending");
    dyn_str_appendf(&ds, "  Assigned:     %s\n", sqlite3_column_text(stmt, 5) ? (const char *)sqlite3_column_text(stmt, 5) : "unassigned");
    dyn_str_appendf(&ds, "  Dependencies: %s\n", sqlite3_column_text(stmt, 4) ? (const char *)sqlite3_column_text(stmt, 4) : "none");
    dyn_str_appendf(&ds, "  Created At:   %s\n", sqlite3_column_text(stmt, 6) ? (const char *)sqlite3_column_text(stmt, 6) : "");
    dyn_str_appendf(&ds, "  Updated At:   %s\n", sqlite3_column_text(stmt, 7) ? (const char *)sqlite3_column_text(stmt, 7) : "");
    dyn_str_appendf(&ds, "  Description:  %s\n", sqlite3_column_text(stmt, 2) ? (const char *)sqlite3_column_text(stmt, 2) : "(no description)");
    sqlite3_finalize(stmt);
    return ds.data;
}

/* Minimal scheduler: a 5-field cron spec (min hour dom month dow) with `*`,
   N, a-b, lists and step values (field/step), plus "N s|m|h|d" intervals. Next epoch
   (UTC-aligned minute) strictly after `now`, or 0 when the spec cannot be
   satisfied within a year. Reasons for existing: the previous code stored
   CURRENT_TIMESTAMP as next_run and fired every job whose last_run was NULL,
   so a job scheduled for 1 January fired the moment cron_tick ran. */
static bool cron_field_match(const char *field, int value, int min, int max) {
    if (!field || !*field) return false;
    if (strcmp(field, "*") == 0) return true;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", field);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int step = 1;
        char *slash = strchr(tok, '/');
        size_t base_len = slash ? (size_t)(slash - tok) : strlen(tok);
        char base[64];
        snprintf(base, sizeof(base), "%.*s", (int)base_len, tok);
        if (slash) { step = atoi(slash + 1); if (step <= 0) step = 1; }
        int lo, hi;
        if (strcmp(base, "*") == 0) { lo = min; hi = max; }
        else if (strchr(base, '-')) {
            char *dash = strchr(base, '-');
            *dash = '\0';
            lo = atoi(base);
            hi = atoi(dash + 1);
        } else {
            lo = atoi(base);
            hi = slash ? max : lo;
        }
        if (value < lo || value > hi) continue;
        if ((value - lo) % step == 0) return true;
    }
    return false;
}

static long long cron_next_after(const char *spec, time_t now) {
    if (!spec || !*spec) return 0;

    /* Interval form: "90s", "5m", "2h", "1d", "every 5m". */
    const char *iv = spec;
    if (strncmp(iv, "every ", 6) == 0) iv += 6;
    {
        char unit = 0;
        long n = 0;
        if (sscanf(iv, "%ld%c", &n, &unit) == 2 && n > 0) {
            long mult = 0;
            if (unit == 's') mult = 1;
            else if (unit == 'm') mult = 60;
            else if (unit == 'h') mult = 3600;
            else if (unit == 'd') mult = 86400;
            if (mult > 0) return (long long)(now + n * mult);
        }
    }

    /* Common nicknames (@hourly, @daily, ...) map to the equivalent 5-field
       form; anything else starting with '@' is not a schedule. */
    if (spec[0] == '@') {
        const char *mapped = NULL;
        if (strcmp(spec, "@hourly") == 0) mapped = "0 * * * *";
        else if (strcmp(spec, "@daily") == 0 || strcmp(spec, "@midnight") == 0) mapped = "0 0 * * *";
        else if (strcmp(spec, "@weekly") == 0) mapped = "0 0 * * 0";
        else if (strcmp(spec, "@monthly") == 0) mapped = "0 0 1 * *";
        else if (strcmp(spec, "@yearly") == 0 || strcmp(spec, "@annually") == 0) mapped = "0 0 1 1 *";
        if (!mapped) return 0;
        spec = mapped;
    }

    char f[5][32];
    if (sscanf(spec, "%31s %31s %31s %31s %31s", f[0], f[1], f[2], f[3], f[4]) != 5) return 0;

    time_t t = now - (now % 60) + 60;
    for (int i = 0; i < 60 * 24 * 366; i++, t += 60) {
        struct tm tm;
        if (!gmtime_r(&t, &tm)) return 0;
        if (!cron_field_match(f[0], tm.tm_min, 0, 59)) continue;
        if (!cron_field_match(f[1], tm.tm_hour, 0, 23)) continue;
        if (!cron_field_match(f[2], tm.tm_mday, 1, 31)) continue;
        if (!cron_field_match(f[3], tm.tm_mon + 1, 1, 12)) continue;
        if (!cron_field_match(f[4], tm.tm_wday, 0, 6) &&
            !(tm.tm_wday == 0 && cron_field_match(f[4], 7, 0, 7))) continue;
        return (long long)t;
    }
    return 0;
}

static void cron_format_utc(long long epoch, char *out, size_t cap) {
    time_t t = (time_t)epoch;
    struct tm tm;
    if (!gmtime_r(&t, &tm)) { snprintf(out, cap, "%s", "1970-01-01 00:00:00"); return; }
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tm);
}

int64_t belya_agent_cron_create(BelyaAgent *agent, const char *name, const char *schedule_cron, const char *prompt) {
    if (!agent || !agent->db || !name || !schedule_cron || !prompt) return -1;
    long long next_at = cron_next_after(schedule_cron, time(NULL));
    /* An unparseable schedule used to be stored happily with next_run_at set to
       9999-12-31: a job that reports success and can never fire. Refuse it. */
    if (next_at <= 0) return -1;
    char next_buf[32];
    cron_format_utc(next_at, next_buf, sizeof(next_buf));

    const char *sql = "INSERT INTO cron_jobs (name, schedule_cron, prompt, next_run_at, is_active) "
                      "VALUES (?, ?, ?, ?, 1) "
                      "ON CONFLICT(name) DO UPDATE SET schedule_cron=excluded.schedule_cron, prompt=excluded.prompt, "
                      "next_run_at=excluded.next_run_at, is_active=1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, schedule_cron, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, prompt, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, next_buf, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return -1;
    belya_agent_log_timeline(agent, "cron_created", name);
    /* last_insert_rowid() is only meaningful for the statement that just ran:
       after log_timeline() it is the timeline row, and after ON CONFLICT DO
       UPDATE it is stale anyway. Read the job's own id back by name. */
    int64_t job_id = -1;
    sqlite3_stmt *idq = NULL;
    if (sqlite3_prepare_v2(agent->db, "SELECT id FROM cron_jobs WHERE name = ?;", -1, &idq, NULL) == SQLITE_OK) {
        sqlite3_bind_text(idq, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(idq) == SQLITE_ROW) job_id = sqlite3_column_int64(idq, 0);
        sqlite3_finalize(idq);
    }
    return job_id;
}

char *belya_agent_cron_list(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Cron database not active.");
    DynString ds = dyn_str_new();
    const char *sql = "SELECT id, name, schedule_cron, prompt, is_active, last_run_at, next_run_at FROM cron_jobs ORDER BY id ASC;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return xstrdup("Failed to query cron jobs.");
    dyn_str_append(&ds, "=== Scheduled Cron Jobs ===\n");
    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        count++;
        int64_t cid = sqlite3_column_int64(stmt, 0);
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        const char *cron = (const char *)sqlite3_column_text(stmt, 2);
        const char *prompt = (const char *)sqlite3_column_text(stmt, 3);
        int active = sqlite3_column_int(stmt, 4);
        const char *lrun = (const char *)sqlite3_column_text(stmt, 5);
        const char *nrun = (const char *)sqlite3_column_text(stmt, 6);
        dyn_str_appendf(&ds, "[#%lld] [%s] '%s' (%s) | prompt: '%.60s...' | last_run: %s | next_run: %s\n",
            (long long)cid, active ? "active" : "paused", name ? name : "", cron ? cron : "",
            prompt ? prompt : "", lrun ? lrun : "never", nrun ? nrun : "pending");
    }
    sqlite3_finalize(stmt);
    if (count == 0) {
        dyn_str_append(&ds, "No cron jobs registered.\n");
    }
    return ds.data;
}

int belya_agent_cron_tick(BelyaAgent *agent, DynString *out_logs) {
    if (!agent || !agent->db) return 0;
    /* next_run_at is authoritative: a job whose last_run is NULL is NOT due
       just because it has never run (that fired far-future jobs immediately). */
    const char *sql = "SELECT id, name, schedule_cron, prompt FROM cron_jobs "
                      "WHERE is_active = 1 AND next_run_at IS NOT NULL AND next_run_at <= CURRENT_TIMESTAMP;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return 0;
    int fired = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int64_t cid = sqlite3_column_int64(stmt, 0);
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        const char *prompt = (const char *)sqlite3_column_text(stmt, 3);
        fired++;
        if (out_logs) {
            dyn_str_appendf(out_logs, "[Cron Fired] Job '%s' (#%lld): %s\n", name ? name : "", (long long)cid, prompt ? prompt : "");
        }
        belya_agent_log_timeline(agent, "cron_fired", name ? name : "job");

        const char *spec = (const char *)sqlite3_column_text(stmt, 2);
        long long next_at = spec ? cron_next_after(spec, time(NULL)) : 0;
        char next_buf[32];
        if (next_at > 0) cron_format_utc(next_at, next_buf, sizeof(next_buf));
        else snprintf(next_buf, sizeof(next_buf), "%s", "9999-12-31 23:59:59");

        sqlite3_stmt *up = NULL;
        const char *up_sql = "UPDATE cron_jobs SET last_run_at = CURRENT_TIMESTAMP, "
                             "next_run_at = ? WHERE id = ?;";
        if (sqlite3_prepare_v2(agent->db, up_sql, -1, &up, NULL) == SQLITE_OK) {
            sqlite3_bind_text(up, 1, next_buf, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(up, 2, cid);
            sqlite3_step(up);
            sqlite3_finalize(up);
        }
    }
    sqlite3_finalize(stmt);
    return fired;
}

char *belya_agent_dream_sweep(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Memory database not active.");
    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Memory Consolidation & Auto-Dream Sweep ===\n");

    const char *sql = "SELECT session_id, role, content FROM session_messages "
                      "WHERE role = 'assistant' AND LENGTH(content) > 40 "
                      "ORDER BY id DESC LIMIT 10;";
    sqlite3_stmt *stmt = NULL;
    int consolidated = 0;
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *sid = (const char *)sqlite3_column_text(stmt, 0);
            const char *cnt = (const char *)sqlite3_column_text(stmt, 2);
            if (cnt && strlen(cnt) > 0) {
                char topic[128];
                snprintf(topic, sizeof(topic), "dream_insight_session_%s", sid ? sid : "general");
                belya_agent_persist_memory_scoped(agent, topic, cnt, "consolidation", "dream");
                consolidated++;
            }
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_wal_checkpoint_v2(agent->db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);

    dyn_str_appendf(&ds, "Consolidated %d salient conversation turns into long-term biological memory.\n", consolidated);
    dyn_str_append(&ds, "WAL checkpoint truncated; FTS5 indices updated.\n");
    belya_agent_log_timeline(agent, "dream_sweep", "Auto-dream consolidated cross-session memories");
    return ds.data;
}

bool belya_agent_create_checkpoint(BelyaAgent *agent, const char *label) {
    if (!agent || !agent->db) return false;

    char sha[128] = {0};
    FILE *p = popen("git stash create 2>/dev/null", "r");
    if (p) {
        if (fgets(sha, sizeof(sha), p)) {
            sha[strcspn(sha, "\r\n")] = '\0';
        }
        pclose(p);
    }

    if (strlen(sha) == 0) {
        FILE *p2 = popen("git rev-parse HEAD 2>/dev/null", "r");
        if (p2) {
            if (fgets(sha, sizeof(sha), p2)) {
                sha[strcspn(sha, "\r\n")] = '\0';
            }
            pclose(p2);
        }
    }

    if (strlen(sha) == 0) {
        strncpy(sha, "clean_working_tree", sizeof(sha) - 1);
    }

    sqlite3_stmt *stmt;
    const char *sql = "INSERT INTO agent_checkpoints (label, git_tree_sha, turn_id, msg_count) VALUES (?, ?, ?, ?);";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, label ? label : "checkpoint", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, sha, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, (int)agent->turn_count);
        sqlite3_bind_int(stmt, 4, (int)agent->msg_count);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    char log_summary[256];
    snprintf(log_summary, sizeof(log_summary), "Checkpoint: '%s' [Turn %zu | Msg %zu | SHA: %.8s]",
        label ? label : "auto", agent->turn_count, agent->msg_count, sha);
    belya_agent_log_timeline(agent, "checkpoint_created", log_summary);
    return true;
}

bool belya_agent_rollback_to_checkpoint(BelyaAgent *agent, const char *checkpoint_id) {
    if (!agent || !agent->db) return false;
    sqlite3_stmt *stmt;
    const char *sql = NULL;
    if (checkpoint_id && strlen(checkpoint_id) > 0) {
        sql = "SELECT id, label, git_tree_sha, msg_count FROM agent_checkpoints WHERE id = ? OR label = ? ORDER BY id DESC LIMIT 1;";
    } else {
        sql = "SELECT id, label, git_tree_sha, msg_count FROM agent_checkpoints ORDER BY id DESC LIMIT 1;";
    }

    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;

    if (checkpoint_id && strlen(checkpoint_id) > 0) {
        sqlite3_bind_text(stmt, 1, checkpoint_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, checkpoint_id, -1, SQLITE_STATIC);
    }

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return false;
    }

    int cid = sqlite3_column_int(stmt, 0);
    const char *label = (const char *)sqlite3_column_text(stmt, 1);
    const char *sha = (const char *)sqlite3_column_text(stmt, 2);
    int target_msg_count = sqlite3_column_int(stmt, 3);

    if (sha && is_valid_hex_sha(sha)) {
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "git checkout %s -- . 2>/dev/null || git restore --source=%s . 2>/dev/null", sha, sha);
        int ret = system(cmd);
        (void)ret;
    }

    if (target_msg_count > 0 && (size_t)target_msg_count < agent->msg_count) {
        for (size_t i = target_msg_count; i < agent->msg_count; i++) {
            free_single_message(&agent->messages[i]);
        }
        agent->msg_count = target_msg_count;
    }

    char log_summary[256];
    snprintf(log_summary, sizeof(log_summary), "Rollback to checkpoint #%d '%s' (Restored to %d messages)",
        cid, label ? label : "", target_msg_count);
    belya_agent_log_timeline(agent, "checkpoint_rollback", log_summary);

    sqlite3_finalize(stmt);
    return true;
}

char *belya_agent_list_checkpoints(BelyaAgent *agent) {
    if (!agent || !agent->db) return xstrdup("Checkpoint store not active.");
    sqlite3_stmt *stmt;
    const char *sql = "SELECT id, label, git_tree_sha, turn_id, msg_count, created_at FROM agent_checkpoints ORDER BY id DESC LIMIT 15;";
    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return xstrdup("Failed to query checkpoints table.");
    }

    DynString ds = dyn_str_new();
    dyn_str_append(&ds, "=== Agent Git & History Checkpoints ===\n");
    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int id = sqlite3_column_int(stmt, 0);
        const char *lbl = (const char *)sqlite3_column_text(stmt, 1);
        const char *sha = (const char *)sqlite3_column_text(stmt, 2);
        int turn = sqlite3_column_int(stmt, 3);
        int msgs = sqlite3_column_int(stmt, 4);
        const char *ts = (const char *)sqlite3_column_text(stmt, 5);

        dyn_str_appendf(&ds, "• [#%d] \"%s\" | Turn: %d | Msgs: %d | SHA: %.8s | Created: %s\n",
            id, lbl ? lbl : "auto", turn, msgs, sha ? sha : "", ts ? ts : "");
        count++;
    }
    sqlite3_finalize(stmt);
    if (count == 0) dyn_str_append(&ds, "No checkpoints recorded yet. Use /checkpoint <label> to record state.");
    return ds.data;
}

bool belya_agent_export_trajectory(BelyaAgent *agent, const char *session_id, const char *out_path) {
    if (!agent) return false;

    char default_path[256];
    if (!out_path || strlen(out_path) == 0) {
        time_t now = time(NULL);
        struct tm *tm = gmtime(&now);
        strftime(default_path, sizeof(default_path), "trajectory_%Y%m%d_%H%M%S.jsonl", tm);
        out_path = default_path;
    }

    FILE *f = fopen(out_path, "a");
    if (!f) return false;

    JsonValue *root = json_create_object();
    JsonValue *msgs_arr = json_create_array();

    if (session_id && strlen(session_id) > 0 && agent->db) {
        sqlite3_stmt *stmt;
        const char *sql = "SELECT role, content, tool_call_id, tool_calls_json FROM session_messages WHERE session_id = ? ORDER BY idx ASC;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *role = (const char *)sqlite3_column_text(stmt, 0);
                const char *content = (const char *)sqlite3_column_text(stmt, 1);
                const char *tid = (const char *)sqlite3_column_text(stmt, 2);
                const char *tc_json = (const char *)sqlite3_column_text(stmt, 3);

                JsonValue *m = json_create_object();
                json_obj_add(m, "role", json_create_string(role ? role : "user"));
                json_obj_add(m, "content", json_create_string(content ? content : ""));
                if (tid && strlen(tid) > 0) {
                    json_obj_add(m, "tool_call_id", json_create_string(tid));
                }
                if (tc_json && strlen(tc_json) > 0) {
                    JsonValue *tcs = json_parse(tc_json);
                    if (tcs) json_obj_add(m, "tool_calls", tcs);
                }
                json_arr_add(msgs_arr, m);
            }
            sqlite3_finalize(stmt);
        }
    } else {
        for (size_t i = 0; i < agent->msg_count; i++) {
            JsonValue *m = json_create_object();
            json_obj_add(m, "role", json_create_string(agent->messages[i].role));
            json_obj_add(m, "content", json_create_string(agent->messages[i].content ? agent->messages[i].content : ""));
            if (agent->messages[i].tool_call_id) {
                json_obj_add(m, "tool_call_id", json_create_string(agent->messages[i].tool_call_id));
            }
            if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                JsonValue *tcs = json_create_array();
                for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                    JsonValue *tc = json_create_object();
                    json_obj_add(tc, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                    json_obj_add(tc, "type", json_create_string("function"));
                    JsonValue *fn = json_create_object();
                    json_obj_add(fn, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                    json_obj_add(fn, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                    json_obj_add(tc, "function", fn);
                    json_arr_add(tcs, tc);
                }
                json_obj_add(m, "tool_calls", tcs);
            }
            json_arr_add(msgs_arr, m);
        }
    }

    json_obj_add(root, "messages", msgs_arr);
    char *serialized = json_serialize(root);
    if (serialized) {
        fprintf(f, "%s\n", serialized);
        free(serialized);
    }
    json_free(root);
    fclose(f);

    char summary[512];
    snprintf(summary, sizeof(summary), "Trajectory exported to %s", out_path);
    belya_agent_log_timeline(agent, "trajectory_exported", summary);
    return true;
}

bool belya_agent_export_sharegpt(BelyaAgent *agent, const char *session_id, const char *out_path) {
    if (!agent) return false;

    char default_path[256];
    if (!out_path || strlen(out_path) == 0) {
        time_t now = time(NULL);
        struct tm *tm = gmtime(&now);
        strftime(default_path, sizeof(default_path), "sharegpt_%Y%m%d_%H%M%S.jsonl", tm);
        out_path = default_path;
    }

    FILE *f = fopen(out_path, "a");
    if (!f) return false;

    JsonValue *root = json_create_object();
    JsonValue *convs_arr = json_create_array();

    if (session_id && strlen(session_id) > 0 && agent->db) {
        sqlite3_stmt *stmt;
        const char *sql = "SELECT role, content FROM session_messages WHERE session_id = ? ORDER BY idx ASC;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *role = (const char *)sqlite3_column_text(stmt, 0);
                const char *content = (const char *)sqlite3_column_text(stmt, 1);

                const char *from_role = "gpt";
                if (!role || strcmp(role, "system") == 0) from_role = "system";
                else if (strcmp(role, "user") == 0) from_role = "human";
                else if (strcmp(role, "assistant") == 0) from_role = "gpt";
                else if (strcmp(role, "tool") == 0) from_role = "tool";

                JsonValue *m = json_create_object();
                json_obj_add(m, "from", json_create_string(from_role));
                json_obj_add(m, "value", json_create_string(content ? content : ""));
                json_arr_add(convs_arr, m);
            }
            sqlite3_finalize(stmt);
        }
    } else {
        for (size_t i = 0; i < agent->msg_count; i++) {
            const char *from_role = "gpt";
            if (!agent->messages[i].role || strcmp(agent->messages[i].role, "system") == 0) from_role = "system";
            else if (strcmp(agent->messages[i].role, "user") == 0) from_role = "human";
            else if (strcmp(agent->messages[i].role, "assistant") == 0) from_role = "gpt";
            else if (strcmp(agent->messages[i].role, "tool") == 0) from_role = "tool";

            JsonValue *m = json_create_object();
            json_obj_add(m, "from", json_create_string(from_role));
            json_obj_add(m, "value", json_create_string(agent->messages[i].content ? agent->messages[i].content : ""));
            json_arr_add(convs_arr, m);
        }
    }

    json_obj_add(root, "conversations", convs_arr);
    char *serialized = json_serialize(root);
    if (serialized) {
        fprintf(f, "%s\n", serialized);
        free(serialized);
    }
    json_free(root);
    fclose(f);

    char summary[512];
    snprintf(summary, sizeof(summary), "ShareGPT trajectory exported to %s", out_path);
    belya_agent_log_timeline(agent, "sharegpt_exported", summary);
    return true;
}

bool belya_agent_export_dpo(BelyaAgent *agent, const char *session_id, const char *out_path) {
    if (!agent) return false;

    char default_path[256];
    if (!out_path || strlen(out_path) == 0) {
        time_t now = time(NULL);
        struct tm *tm = gmtime(&now);
        strftime(default_path, sizeof(default_path), "dpo_%Y%m%d_%H%M%S.jsonl", tm);
        out_path = default_path;
    }

    FILE *f = fopen(out_path, "a");
    if (!f) return false;

    /* Session messages come from the DB when a session id was given (the CLI
       export runs after a restart with an empty in-memory history); otherwise
       from this agent's in-memory conversation. */
    typedef struct { char *role; char *content; } ExpMsg;
    ExpMsg *msgs = NULL;
    size_t msg_count = 0;
    if (session_id && *session_id && agent->db) {
        sqlite3_stmt *stmt = NULL;
        const char *sql = "SELECT role, content FROM session_messages WHERE session_id = ? ORDER BY idx ASC;";
        if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
            size_t cap = 0;
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                if (msg_count == cap) {
                    size_t ncap = cap ? cap * 2 : 64;
                    ExpMsg *nm = realloc(msgs, ncap * sizeof(*nm));
                    if (!nm) break;
                    msgs = nm;
                    cap = ncap;
                }
                const char *r = (const char *)sqlite3_column_text(stmt, 0);
                const char *c = (const char *)sqlite3_column_text(stmt, 1);
                msgs[msg_count].role = strdup(r ? r : "");
                msgs[msg_count].content = strdup(c ? c : "");
                if (!msgs[msg_count].role || !msgs[msg_count].content) {
                    free(msgs[msg_count].role);
                    free(msgs[msg_count].content);
                    break;
                }
                msg_count++;
            }
            sqlite3_finalize(stmt);
        }
    } else {
        msgs = calloc(agent->msg_count ? agent->msg_count : 1, sizeof(*msgs));
        if (msgs) {
            for (size_t i = 0; i < agent->msg_count; i++) {
                msgs[i].role = strdup(agent->messages[i].role ? agent->messages[i].role : "");
                msgs[i].content = strdup(agent->messages[i].content ? agent->messages[i].content : "");
                if (!msgs[i].role || !msgs[i].content) break;
                msg_count++;
            }
        }
    }

    int emitted_pairs = 0;

    // Scan the conversation for preference triples (prompt, chosen, rejected)
    for (size_t i = 0; i < msg_count; i++) {
        if (!msgs[i].role || strcmp(msgs[i].role, "user") != 0) continue;
        const char *prompt_text = msgs[i].content ? msgs[i].content : "";

        const char *chosen_text = NULL;
        const char *rejected_text = NULL;

        // Inspect subsequent assistant and tool responses for failure-recovery or final solution
        for (size_t j = i + 1; j < msg_count; j++) {
            if (msgs[j].role && strcmp(msgs[j].role, "user") == 0) break;

            if (msgs[j].role && strcmp(msgs[j].role, "tool") == 0) {
                const char *tc = msgs[j].content;
                if (tc && (strstr(tc, "Error:") || strstr(tc, "FAILED") || strstr(tc, "denied"))) {
                    // Preceding assistant turn produced a rejected attempt
                    if (j > 0 && msgs[j - 1].role && strcmp(msgs[j - 1].role, "assistant") == 0) {
                        rejected_text = msgs[j - 1].content;
                    }
                }
            } else if (msgs[j].role && strcmp(msgs[j].role, "assistant") == 0) {
                chosen_text = msgs[j].content;
            }
        }

        if (!chosen_text) continue;
        if (!rejected_text) {
            rejected_text = "I am unable to complete this request or resolve the specified task.";
        }

        JsonValue *pair = json_create_object();
        json_obj_add(pair, "prompt", json_create_string(prompt_text));
        json_obj_add(pair, "chosen", json_create_string(chosen_text));
        json_obj_add(pair, "rejected", json_create_string(rejected_text));

        char *serialized = json_serialize(pair);
        if (serialized) {
            fprintf(f, "%s\n", serialized);
            free(serialized);
            emitted_pairs++;
        }
        json_free(pair);
    }

    for (size_t i = 0; i < msg_count; i++) {
        free(msgs[i].role);
        free(msgs[i].content);
    }
    free(msgs);

    fclose(f);

    char summary[512];
    snprintf(summary, sizeof(summary), "DPO dataset (%d pairs) exported to %s", emitted_pairs, out_path);
    belya_agent_log_timeline(agent, "dpo_exported", summary);
    /* A zero-pair export used to return true and leave a 0-byte file: a silent
       no-op is worse than a failure, because the caller sees exit 0. */
    return emitted_pairs > 0;
}

char *belya_agent_search_conversations(BelyaAgent *agent, const char *query) {
    if (!agent || !agent->db) return xstrdup("Database not available for conversation history search.");
    if (!query || strlen(query) == 0) return xstrdup("Error: Missing query string for conversation search.");

    DynString out = dyn_str_new();
    sqlite3_stmt *stmt;
    const char *sql = "SELECT s.id, s.title, s.created_at, m.role, m.content "
                      "FROM session_messages m JOIN sessions s ON m.session_id = s.id "
                      "WHERE m.content LIKE ? AND m.role IN ('user', 'assistant') "
                      "ORDER BY m.id DESC LIMIT 10;";

    if (sqlite3_prepare_v2(agent->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        char pattern[512];
        snprintf(pattern, sizeof(pattern), "%%%s%%", query);
        sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC);

        dyn_str_appendf(&out, "=== Historical Conversation Search Results for '%s' ===\n\n", query);
        int matches = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            matches++;
            const char *sid = (const char *)sqlite3_column_text(stmt, 0);
            const char *title = (const char *)sqlite3_column_text(stmt, 1);
            const char *ts = (const char *)sqlite3_column_text(stmt, 2);
            const char *role = (const char *)sqlite3_column_text(stmt, 3);
            const char *content = (const char *)sqlite3_column_text(stmt, 4);

            dyn_str_appendf(&out, "[Session: %s (%s) | %s]\n%s: %s\n\n",
                sid ? sid : "unknown", title ? title : "session", ts ? ts : "",
                role ? role : "msg", content ? content : "");
        }
        sqlite3_finalize(stmt);

        if (matches == 0) {
            dyn_str_append(&out, "No matching past conversations found for query.");
        }
    } else {
        dyn_str_append(&out, "Error querying past conversation messages.");
    }

    return out.data;
}

/* The tools array borrows each schema's `parameters` object from the agent.
   Freeing it outright frees those objects and leaves agent->schemas[] pointing
   at freed memory, so the next step rebuilds tools from a dangling pointer and
   agent_free() later double-frees it. Detach the borrowed subtree first. */
static void free_tools_array_shallow(JsonValue *tools) {
    if (!tools) return;
    if (tools->type == JSON_ARRAY) {
        for (size_t i = 0; i < tools->u.array.count; i++) {
            JsonValue *t = tools->u.array.items[i];
            if (!t || t->type != JSON_OBJECT) continue;
            JsonValue *fn = json_obj_get(t, "function");
            if (!fn || fn->type != JSON_OBJECT) continue;
            for (size_t k = 0; k < fn->u.object.count; k++) {
                if (fn->u.object.members[k].key &&
                    strcmp(fn->u.object.members[k].key, "parameters") == 0) {
                    fn->u.object.members[k].value = NULL;
                }
            }
        }
    }
    json_free(tools);
}

void belya_agent_release_tools(JsonValue *tools) {
    free_tools_array_shallow(tools);
}

/* Assemble the two halves of one model request: the messages array (system
   prefix, history, ephemeral skill/telemetry injections) and the tool schema
   array. belya_agent_step() calls this immediately before the model call, and
   `belya --dump-prompt` calls it against a recorded session, so both paths are
   identical by construction instead of by imitation. Caller owns both arrays.
   In dump mode the self-telemetry line carries frozen PID/RSS values so two
   builds can be diffed without process noise. */
void belya_agent_build_request(BelyaAgent *agent, JsonValue **out_messages, JsonValue **out_tools) {
    if (out_messages) *out_messages = NULL;
    if (out_tools) *out_tools = NULL;
    if (!agent) return;

    // Zone 3: Match active procedural skill on recent user prompt
    const char *last_user_prompt = NULL;
    for (ssize_t ui = (ssize_t)agent->msg_count - 1; ui >= 0; ui--) {
        if (agent->messages[ui].role && strcmp(agent->messages[ui].role, "user") == 0) {
            last_user_prompt = agent->messages[ui].content;
            break;
        }
    }
    char *active_skill = last_user_prompt ? belya_agent_match_skill_for_prompt(agent, last_user_prompt) : NULL;

    // 1. Build messages array (Zone 1 Pinned Prefix, Zone 2 Append-Only History, Zone 3 Ephemeral Injection)
    JsonValue *messages_arr = json_create_array();
    for (size_t i = 0; i < agent->msg_count; i++) {
        JsonValue *m = json_create_object();
        json_obj_add(m, "role", json_create_string(agent->messages[i].role));
        if (i == 0) {
            bool use_anthropic_cache_blocks = false;
            if (agent->gateway && agent->gateway->prompt_caching && agent->gateway->endpoint) {
                if (strstr(agent->gateway->endpoint, "openrouter.ai") != NULL ||
                    strstr(agent->gateway->endpoint, "anthropic.com") != NULL ||
                    strstr(agent->gateway->endpoint, "anthropic") != NULL) {
                    use_anthropic_cache_blocks = true;
                }
            }

            const char *raw_sys = agent->messages[0].content ? agent->messages[0].content : "";
            const char *existing_boundary = strstr(raw_sys, SYSTEM_PROMPT_DYNAMIC_BOUNDARY);

            DynString static_part = dyn_str_new();
            DynString dynamic_part = dyn_str_new();
            if (existing_boundary) {
                dyn_str_append_len(&static_part, raw_sys, (size_t)(existing_boundary - raw_sys));
                dyn_str_append(&dynamic_part, existing_boundary);
                if (dynamic_part.len > 0 && dynamic_part.data[dynamic_part.len - 1] != '\n') {
                    dyn_str_append(&dynamic_part, "\n");
                }
            } else {
                dyn_str_append(&static_part, raw_sys);
                dyn_str_append(&dynamic_part, SYSTEM_PROMPT_DYNAMIC_BOUNDARY);
            }
            if (agent->gateway && agent->gateway->model) {
                const char *provider = provider_label(agent->gateway->endpoint);
                dyn_str_appendf(&dynamic_part, "Active Model: %s (Provider: %s).\nWhen asked what model, LLM, or backend you are currently running, identify yourself as Belya powered by '%s' via %s.\n",
                                agent->gateway->model, provider, agent->gateway->model, provider);
            }

            if (strstr(dynamic_part.data, "=== Repository Factsheet") == NULL) {
                dyn_str_append(&dynamic_part, "\n=== Repository Factsheet (Auto-Detected) ===\n");
                if (access("Makefile", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: C/POSIX Makefile\nPrimary Verification: 'make test'\n");
                } else if (access("Cargo.toml", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Rust / Cargo\nPrimary Verification: 'cargo test'\n");
                } else if (access("package.json", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Node / TypeScript\nPrimary Verification: 'npm test'\n");
                } else if (access("CMakeLists.txt", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: CMake\nPrimary Verification: 'ctest'\n");
                } else if (access("go.mod", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Go Module\nPrimary Verification: 'go test ./...'\n");
                } else if (access("pyproject.toml", F_OK) == 0) {
                    dyn_str_append(&dynamic_part, "Project Engine: Python\nPrimary Verification: 'pytest'\n");
                }

                FILE *gh = fopen(".git/HEAD", "r");
                if (gh) {
                    char head_buf[256];
                    if (fgets(head_buf, sizeof(head_buf), gh)) {
                        char *nl = strchr(head_buf, '\n');
                        if (nl) *nl = '\0';
                        char *cr = strchr(head_buf, '\r');
                        if (cr) *cr = '\0';
                        if (strncmp(head_buf, "ref: refs/heads/", 16) == 0) {
                            dyn_str_appendf(&dynamic_part, "Git Branch: %s\n", head_buf + 16);
                        } else if (strlen(head_buf) > 0) {
                            head_buf[10] = '\0';
                            dyn_str_appendf(&dynamic_part, "Git Commit: %s (detached)\n", head_buf);
                        }
                    }
                    fclose(gh);
                }

                if (agent->user_data) {
                    char *repo_map = belya_harness_generate_repo_map((BelyaHarness *)agent->user_data, 350);
                    if (repo_map) {
                        dyn_str_appendf(&dynamic_part, "\n=== Architecture & Symbol Skeleton ===\n%s\n", repo_map);
                        free(repo_map);
                    }
                }
            }

            if (use_anthropic_cache_blocks) {
                JsonValue *content_arr = json_create_array();

                // Block 1: Static prefix with cache_control
                JsonValue *b1 = json_create_object();
                json_obj_add(b1, "type", json_create_string("text"));
                json_obj_add(b1, "text", json_create_string(static_part.data));
                JsonValue *cc1 = json_create_object();
                json_obj_add(cc1, "type", json_create_string("ephemeral"));
                json_obj_add(b1, "cache_control", cc1);
                json_arr_add(content_arr, b1);

                // Block 2: Dynamic suffix without cache_control
                JsonValue *b2 = json_create_object();
                json_obj_add(b2, "type", json_create_string("text"));
                json_obj_add(b2, "text", json_create_string(dynamic_part.data));
                json_arr_add(content_arr, b2);

                json_obj_add(m, "content", content_arr);
            } else {
                DynString sys_content = dyn_str_new();
                dyn_str_append(&sys_content, static_part.data);
                dyn_str_append(&sys_content, dynamic_part.data);
                json_obj_add(m, "content", json_create_string(sys_content.data));
                dyn_str_free(&sys_content);

                // Prompt Caching breakpoint on system instruction (Zone 1 Pinned Prefix)
                if (agent->gateway && agent->gateway->prompt_caching) {
                    JsonValue *cc = json_create_object();
                    json_obj_add(cc, "type", json_create_string("ephemeral"));
                    json_obj_add(m, "cache_control", cc);
                }
            }
            dyn_str_free(&static_part);
            dyn_str_free(&dynamic_part);
        } else {
            json_obj_add(m, "content", json_create_string(agent->messages[i].content));
        }
        if (agent->messages[i].tool_call_id) {
            json_obj_add(m, "tool_call_id", json_create_string(agent->messages[i].tool_call_id));
        }

        if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
            JsonValue *tcs = json_create_array();
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                JsonValue *tc = json_create_object();
                json_obj_add(tc, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                json_obj_add(tc, "type", json_create_string("function"));
                JsonValue *fn = json_create_object();
                json_obj_add(fn, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                json_obj_add(fn, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                json_obj_add(tc, "function", fn);
                json_arr_add(tcs, tc);
            }
            json_obj_add(m, "tool_calls", tcs);
        }
        json_arr_add(messages_arr, m);
    }

    // Zone 3: Inject matched procedural skill ephemeral guidance into messages_arr
    if (active_skill) {
        JsonValue *sk_msg = json_create_object();
        json_obj_add(sk_msg, "role", json_create_string("system"));
        DynString sk_ds = dyn_str_new();
        dyn_str_append(&sk_ds, "=== Active Procedural Skill Guidance ===\n");
        dyn_str_append(&sk_ds, active_skill);
        dyn_str_append(&sk_ds, "\nFollow these procedural instructions precisely for this turn.");
        json_obj_add(sk_msg, "content", json_create_string(sk_ds.data));
        dyn_str_free(&sk_ds);
        json_arr_add(messages_arr, sk_msg);
        free(active_skill);
    }

    // Zone 3b: Inject Ephemeral Self-Telemetry & Proprioception Banner
    {
        JsonValue *telem_msg = json_create_object();
        json_obj_add(telem_msg, "role", json_create_string("system"));
        DynString telem_ds = dyn_str_new();
        size_t est_tok = belya_agent_total_tokens(agent);
        size_t max_tok = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
        double tok_pct = ((double)est_tok / (double)max_tok) * 100.0;
        dyn_str_append(&telem_ds, "=== Belya Internal Self-Telemetry & Proprioception ===\n");
        int telem_pid = agent->prompt_dump_mode ? 0 : (int)getpid();
        double telem_rss = agent->prompt_dump_mode ? 0.0 : belya_get_current_rss_mb();
        dyn_str_appendf(&telem_ds, "PID: %d | Host: %s | Active RSS: %.2f MB | Turn: %zu | Context: ~%zu / %zu tokens (%.1f%%) | Registered Tools: %zu\n",
            telem_pid,
#if defined(__APPLE__)
            "macOS (Darwin)",
#elif defined(__linux__)
            "Linux (POSIX)",
#else
            "POSIX",
#endif
            telem_rss,
            agent->turn_count,
            est_tok,
            max_tok,
            tok_pct,
            agent->schema_count);
        dyn_str_append(&telem_ds, "Operational Rule: Monitor your turn budget and memory footprint. Verify changes before concluding.");
        json_obj_add(telem_msg, "content", json_create_string(telem_ds.data));
        dyn_str_free(&telem_ds);
        json_arr_add(messages_arr, telem_msg);
    }

    // If model does not support API tools (like deepseek-r1 or local falcon in Ollama), inject tool instructions in system message
    if (agent->gateway && agent->gateway->model &&
        (strstr(agent->gateway->model, "deepseek-r1") != NULL ||
         strstr(agent->gateway->model, "falcon") != NULL ||
         strstr(agent->gateway->model, "Falcon") != NULL) &&
        agent->schema_count > 0) {
        JsonValue *tool_guide_msg = json_create_object();
        json_obj_add(tool_guide_msg, "role", json_create_string("system"));
        DynString tg = dyn_str_new();
        dyn_str_append(&tg, "=== Available Tools ===\nTo execute an action, output a JSON object or ```bash codeblock:\n");
        for (size_t s = 0; s < agent->schema_count; s++) {
            dyn_str_appendf(&tg, "- %s: %s\n", agent->schemas[s].name, agent->schemas[s].description);
        }
        dyn_str_append(&tg, "\nExample: {\"name\": \"bash\", \"arguments\": {\"command\": \"ls -la\"}}\n");
        json_obj_add(tool_guide_msg, "content", json_create_string(tg.data));
        dyn_str_free(&tg);
        json_arr_add(messages_arr, tool_guide_msg);
    }

    // 2. Build Tool definitions schema
    JsonValue *tools_arr = json_create_array();
    for (size_t i = 0; i < agent->schema_count; i++) {
        JsonValue *t = json_create_object();
        json_obj_add(t, "type", json_create_string("function"));
        JsonValue *fn = json_create_object();
        json_obj_add(fn, "name", json_create_string(agent->schemas[i].name));
        json_obj_add(fn, "description", json_create_string(agent->schemas[i].description));
        json_obj_add(fn, "parameters", agent->schemas[i].parameters_schema);
        json_obj_add(t, "function", fn);

        // Prompt Caching breakpoint on last tool schema
        if (i == agent->schema_count - 1 && agent->gateway && agent->gateway->prompt_caching) {
            JsonValue *cc = json_create_object();
            json_obj_add(cc, "type", json_create_string("ephemeral"));
            json_obj_add(t, "cache_control", cc);
        }

        json_arr_add(tools_arr, t);
    }

    if (out_messages) *out_messages = messages_arr;
    if (out_tools) *out_tools = tools_arr;
}

ModelGatewayResponse belya_agent_step(BelyaAgent *agent) {
    // Auto-save: save before compaction drops messages, and on turn interval
    if (agent->auto_save_interval > 0 && agent->db) {
        bool should_save = false;
        if (agent->msg_count > 1) {
            if (agent->max_context_messages > 0 && agent->msg_count > agent->max_context_messages)
                should_save = true;
            size_t est_tokens = belya_agent_total_tokens(agent);
            size_t budget = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
            if (est_tokens > ((budget / 100) * 80) && agent->msg_count > 10)
                should_save = true;
        }
        if (agent->turns_since_save >= agent->auto_save_interval)
            should_save = true;
        if (should_save) {
            /* H5: reuse one auto-save id per process instead of minting a new
               session every 5 turns (old behavior grew session_messages at
               O(turns^2/5) with full copies of history). */
            const char *sid = "auto_current";
            const char *title = NULL;
            for (size_t i = 1; i < agent->msg_count; i++) {
                if (agent->messages[i].role && strcmp(agent->messages[i].role, "user") == 0 &&
                    agent->messages[i].content && strlen(agent->messages[i].content) > 0) {
                    title = agent->messages[i].content;
                    break;
                }
            }
            char short_title[128];
            if (title) {
                size_t tlen = strlen(title);
                if (tlen > 100) { memcpy(short_title, title, 97); short_title[97] = '.'; short_title[98] = '.'; short_title[99] = '.'; short_title[100] = '\0'; }
                else { snprintf(short_title, sizeof(short_title), "%s", title); }
            } else {
                snprintf(short_title, sizeof(short_title), "Auto-save turn %zu", agent->turn_count);
            }
            if (belya_agent_save_session(agent, sid, short_title)) {
                char auto_msg[96];
                snprintf(auto_msg, sizeof(auto_msg), "Session auto-saved (turn %zu)", agent->turn_count);
                belya_agent_log_timeline(agent, "auto_save", auto_msg);
                sqlite3_wal_checkpoint_v2(agent->db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
            }
            agent->turns_since_save = 0;
        }
    }
    // Check if context window auto-pruning or token budget compaction is needed
    if (agent->msg_count > 1) {
        bool needs_compaction = false;
        size_t keep = 10;  // default
        const char *reason = NULL;

        if (agent->max_context_messages > 0 && agent->msg_count > agent->max_context_messages) {
            keep = agent->max_context_messages > 20 ? 20 : agent->max_context_messages / 2;
            needs_compaction = true;
            reason = "message count limit";
        }
        size_t est_tokens = belya_agent_total_tokens(agent);
        size_t budget = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
        size_t token_threshold = (budget >= 128000) ? 96000 : ((budget / 100) * agent->compaction_percent);
        if (est_tokens >= token_threshold && agent->msg_count > (agent->compaction_keep > 0 ? agent->compaction_keep : 15)) {
            keep = agent->compaction_keep > 0 ? agent->compaction_keep : 15;
            needs_compaction = true;
            reason = "token budget threshold (96k SOTA guard)";
        } else if (agent->turn_count >= 100 && agent->msg_count > 20) {
            keep = 15;
            needs_compaction = true;
            reason = "turn limit attractor guard (100 turns)";
        }

        if (needs_compaction && agent->db) {
            // Before dropping messages, save their content as a memory entry
            size_t drop_count = agent->msg_count - 1 - keep;
            if (drop_count > 0) {
                DynString dropped = dyn_str_new();
                dyn_str_append(&dropped, "### Archived Conversation (pre-compaction)\n\n");
                // Skip system message (index 0), save user+assistant messages being dropped
                for (size_t i = 1; i < agent->msg_count - keep; i++) {
                    const char *role = agent->messages[i].role ? agent->messages[i].role : "unknown";
                    const char *content = agent->messages[i].content ? agent->messages[i].content : "";
                    dyn_str_appendf(&dropped, "**%s**:\n%s\n\n", role, content);

                    // Also include tool calls if present
                    if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
                        for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                            dyn_str_appendf(&dropped, "  - Tool: %s(%s)\n",
                                agent->messages[i].tool_calls[k].name ? agent->messages[i].tool_calls[k].name : "",
                                agent->messages[i].tool_calls[k].arguments_json ? agent->messages[i].tool_calls[k].arguments_json : "");
                        }
                    }

                    if (dropped.len > 50000) {
                        dyn_str_append(&dropped, "... [truncated at 50KB]\n");
                        break;
                    }
                }

                // Extract a topic from the first user message being dropped
                char topic[128];
                const char *first_user = NULL;
                for (size_t i = 1; i < agent->msg_count - keep; i++) {
                    if (agent->messages[i].role && strcmp(agent->messages[i].role, "user") == 0 &&
                        agent->messages[i].content && strlen(agent->messages[i].content) > 10) {
                        first_user = agent->messages[i].content;
                        break;
                    }
                }
                if (first_user) {
                    size_t tlen = strlen(first_user);
                    if (tlen > 80) { memcpy(topic, first_user, 77); topic[77] = '.'; topic[78] = '.'; topic[79] = '.'; topic[80] = '\0'; }
                    else { snprintf(topic, sizeof(topic), "%s", first_user); }
                } else {
                    snprintf(topic, sizeof(topic), "Compacted conversation (turn %zu)", agent->turn_count);
                }

                belya_agent_persist_memory(agent, topic, dropped.data);
                dyn_str_free(&dropped);
                belya_agent_log_timeline(agent, "memory_before_compaction", topic);
            }

            if (agent->pre_compact_hook) {
                agent->pre_compact_hook(agent->pre_compact_userdata);
            }
            /* Escalate the ladder instead of jumping to eviction: micro-prune,
               then truncate stale tool observations, then middle-out. Tiers 1 and
               2 were never called, so gcc compiled them out of the shipped binary
               and the "5-tier" ladder was really one tier. */
            belya_agent_compact_5tier(agent, COMPACT_TIER_1_MICRO, keep);
            belya_agent_compact_5tier(agent, COMPACT_TIER_2_TRUNCATE_TOOLS, keep);
            belya_agent_compact_5tier(agent, COMPACT_TIER_3_MIDDLE_OUT, keep);

            // Log the compaction
            char comp_msg[128];
            snprintf(comp_msg, sizeof(comp_msg),
                "Compacted context to %zu messages (%s)", keep, reason ? reason : "unknown");
            belya_agent_log_timeline(agent, "auto_compaction", comp_msg);
        }
    }

    JsonValue *messages_arr = NULL;
    JsonValue *tools_arr = NULL;
    belya_agent_build_request(agent, &messages_arr, &tools_arr);

    ModelGatewayResponse resp;
    memset(&resp, 0, sizeof(ModelGatewayResponse));
    if (agent->gateway && agent->gateway->chat_complete) {
        resp = agent->gateway->chat_complete(agent->gateway, messages_arr, tools_arr);
    } else {
        resp.content = xstrdup("Error: Model gateway is not configured or offline.");
    }

    // Accumulate token economics
    agent->total_prompt_tokens += resp.prompt_tokens;
    agent->total_completion_tokens += resp.completion_tokens;
    agent->total_cached_tokens += resp.cached_tokens;

    // Tool Scavenger Fallback: Scan content and reasoning for JSON tool calls if standard tool_calls is empty.
    // For models that support native tools, avoid scanning reasoning content so hypothetical thoughts are not executed.
    // For models like deepseek-r1 where tools schema is stripped, reasoning scan is preserved.
    if (!resp.has_tool_call && (resp.content != NULL || resp.reasoning_content != NULL) && agent->schema_count > 0) {
        const char *known_names[BELYA_HARNESS_MAX_TOOLS];
        size_t known_count = agent->schema_count < BELYA_HARNESS_MAX_TOOLS ? agent->schema_count : BELYA_HARNESS_MAX_TOOLS;
        for (size_t s = 0; s < known_count; s++) {
            known_names[s] = agent->schemas[s].name;
        }

        bool scan_reasoning = true;
        if (agent->gateway && agent->gateway->model) {
            bool is_r1 = (strstr(agent->gateway->model, "deepseek-r1") != NULL);
            if (!is_r1 && resp.content != NULL && strlen(resp.content) > 0) {
                // If model has native tool capabilities and produced content, prioritize content over hypothetical reasoning
                scan_reasoning = false;
            }
        }

        size_t scavenged = model_gateway_scavenge_tool_calls(resp.content,
                                                             scan_reasoning ? resp.reasoning_content : NULL,
                                                             known_names, known_count, // M8: clamped count, not raw schema_count
                                                             &resp.tool_calls);
        if (scavenged > 0) {
            resp.has_tool_call = true;
            resp.tool_call_count = scavenged;
            char scav_msg[128];
            snprintf(scav_msg, sizeof(scav_msg), "Scavenged %zu tool calls from model reasoning/content stream", scavenged);
            belya_agent_log_timeline(agent, "tool_scavenged", scav_msg);
        }
    }

    // Detach shared references before freeing arrays
    for (size_t i = 0; i < tools_arr->u.array.count; i++) {
        JsonValue *t = tools_arr->u.array.items[i];
        JsonValue *fn = json_obj_get(t, "function");
        if (fn) {
            for (size_t m = 0; m < fn->u.object.count; m++) {
                if (fn->u.object.members[m].key && strcmp(fn->u.object.members[m].key, "parameters") == 0) {
                    fn->u.object.members[m].value = NULL;
                }
            }
        }
    }
    free_tools_array_shallow(tools_arr);
    json_free(messages_arr);

    // Append Assistant response to history
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_step\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    /* A transport failure is not something the assistant said. Recording it as
       an assistant turn feeds the model its own error text on the next call, and
       it starts apologising for a network it cannot see. Return the error to
       the caller (which shows the user) without touching history. */
    if (resp.content &&
        (strncmp(resp.content, "Network Error:", 14) == 0 ||
         strncmp(resp.content, "API Error:", 10) == 0)) {
        return resp;
    }

    BelyaMessage *ast_msg = &agent->messages[agent->msg_count++];
    memset(ast_msg, 0, sizeof(BelyaMessage));
    ast_msg->role = xstrdup("assistant");
    ast_msg->content = xstrdup(resp.content ? resp.content : "");
    if (resp.has_tool_call) {
        ast_msg->tool_calls = calloc(resp.tool_call_count, sizeof(ModelParsedToolCall));
        if (ast_msg->tool_calls) {
            ast_msg->tool_call_count = resp.tool_call_count;
            for (size_t i = 0; i < resp.tool_call_count; i++) {
                ast_msg->tool_calls[i].id = xstrdup(resp.tool_calls[i].id ? resp.tool_calls[i].id : "");
                ast_msg->tool_calls[i].name = xstrdup(resp.tool_calls[i].name ? resp.tool_calls[i].name : "");
                ast_msg->tool_calls[i].arguments_json = xstrdup(resp.tool_calls[i].arguments_json ? resp.tool_calls[i].arguments_json : "{}");
            }
        } else {
            ast_msg->tool_call_count = 0;
        }
    }

    agent->turn_count++;
    agent->turns_since_save++;

    return resp;
}

ModelGatewayResponse belya_agent_step_forced_text(BelyaAgent *agent, const char *instruction) {
    if (instruction && strlen(instruction) > 0) {
        belya_agent_add_message(agent, "user", instruction);
    }

    // Build messages array (Zone 1 Pinned Prefix, Zone 2 Append-Only History)
    JsonValue *messages_arr = json_create_array();
    for (size_t i = 0; i < agent->msg_count; i++) {
        JsonValue *m = json_create_object();
        json_obj_add(m, "role", json_create_string(agent->messages[i].role));
        if (i == 0) {
            DynString sys_content = dyn_str_new();
            dyn_str_append(&sys_content, agent->messages[0].content);
            if (agent->gateway && agent->gateway->model) {
                const char *provider = provider_label(agent->gateway->endpoint);
                dyn_str_appendf(&sys_content, "\n\n=== Active Runtime Engine ===\nActive Model: %s (Provider: %s).\nWhen asked what model, LLM, or backend you are currently running, identify yourself as Belya powered by '%s' via %s.\n",
                                agent->gateway->model, provider, agent->gateway->model, provider);
            }
            json_obj_add(m, "content", json_create_string(sys_content.data));
            dyn_str_free(&sys_content);
        } else {
            json_obj_add(m, "content", json_create_string(agent->messages[i].content));
        }
        if (agent->messages[i].tool_call_id) {
            json_obj_add(m, "tool_call_id", json_create_string(agent->messages[i].tool_call_id));
        }
        if (i == 0 && agent->gateway && agent->gateway->prompt_caching) {
            JsonValue *cc = json_create_object();
            json_obj_add(cc, "type", json_create_string("ephemeral"));
            json_obj_add(m, "cache_control", cc);
        }
        if (agent->messages[i].tool_calls && agent->messages[i].tool_call_count > 0) {
            JsonValue *tcs = json_create_array();
            for (size_t k = 0; k < agent->messages[i].tool_call_count; k++) {
                JsonValue *tc = json_create_object();
                json_obj_add(tc, "id", json_create_string(agent->messages[i].tool_calls[k].id));
                json_obj_add(tc, "type", json_create_string("function"));
                JsonValue *fn = json_create_object();
                json_obj_add(fn, "name", json_create_string(agent->messages[i].tool_calls[k].name));
                json_obj_add(fn, "arguments", json_create_string(agent->messages[i].tool_calls[k].arguments_json));
                json_obj_add(tc, "function", fn);
                json_arr_add(tcs, tc);
            }
            json_obj_add(m, "tool_calls", tcs);
        }
        json_arr_add(messages_arr, m);
    }

    // Zone 3b: Inject Ephemeral Self-Telemetry & Proprioception Banner
    {
        JsonValue *telem_msg = json_create_object();
        json_obj_add(telem_msg, "role", json_create_string("system"));
        DynString telem_ds = dyn_str_new();
        size_t est_tok = belya_agent_total_tokens(agent);
        size_t max_tok = agent->max_context_tokens > 0 ? agent->max_context_tokens : 128000;
        double tok_pct = ((double)est_tok / (double)max_tok) * 100.0;
        dyn_str_append(&telem_ds, "=== Belya Internal Self-Telemetry & Proprioception ===\n");
        dyn_str_appendf(&telem_ds, "PID: %d | Host: %s | Active RSS: %.2f MB | Turn: %zu | Context: ~%zu / %zu tokens (%.1f%%) | Registered Tools: %zu\n",
            (int)getpid(),
#if defined(__APPLE__)
            "macOS (Darwin)",
#elif defined(__linux__)
            "Linux (POSIX)",
#else
            "POSIX",
#endif
            belya_get_current_rss_mb(),
            agent->turn_count,
            est_tok,
            max_tok,
            tok_pct,
            agent->schema_count);
        dyn_str_append(&telem_ds, "Operational Rule: Monitor your turn budget and memory footprint. Verify changes before concluding.");
        json_obj_add(telem_msg, "content", json_create_string(telem_ds.data));
        dyn_str_free(&telem_ds);
        json_arr_add(messages_arr, telem_msg);
    }

    // Explicitly pass tools_schema = NULL to force conversational synthesis
    ModelGatewayResponse resp;
    memset(&resp, 0, sizeof(ModelGatewayResponse));
    if (agent->gateway && agent->gateway->chat_complete) {
        resp = agent->gateway->chat_complete(agent->gateway, messages_arr, NULL);
    } else {
        resp.content = xstrdup("Error: Model gateway is not configured or offline.");
    }

    agent->total_prompt_tokens += resp.prompt_tokens;
    agent->total_completion_tokens += resp.completion_tokens;
    agent->total_cached_tokens += resp.cached_tokens;

    json_free(messages_arr);

    // Append Assistant response to history
    if (agent->msg_count >= agent->msg_cap) {
        agent->msg_cap *= 2;
        BelyaMessage *new_msgs = realloc(agent->messages, sizeof(BelyaMessage) * agent->msg_cap);
        if (!new_msgs) {
            fprintf(stderr, "[Fatal] Out of memory in belya_agent_step_forced_text\n");
            abort();
        }
        agent->messages = new_msgs;
    }
    BelyaMessage *ast_msg = &agent->messages[agent->msg_count++];
    memset(ast_msg, 0, sizeof(BelyaMessage));
    ast_msg->role = xstrdup("assistant");
    ast_msg->content = xstrdup(resp.content ? resp.content : "");

    agent->turn_count++;
    agent->turns_since_save++;

    return resp;
}

void belya_agent_set_auto_save_interval(BelyaAgent *agent, size_t interval) {
    if (agent) {
        agent->auto_save_interval = interval;
        agent->turns_since_save = 0;
    }
}

void belya_agent_set_pre_compact_hook(BelyaAgent *agent, BelyaPreCompactHookFn fn, void *userdata) {
    if (agent) {
        agent->pre_compact_hook = fn;
        agent->pre_compact_userdata = userdata;
    }
}

void belya_agent_free(BelyaAgent *agent) {
    if (!agent) return;
    if (agent->db) {
        sqlite3_wal_checkpoint_v2(agent->db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
        sqlite3_close(agent->db);
    }
    for (size_t i = 0; i < agent->msg_count; i++) {
        free_single_message(&agent->messages[i]);
    }
    free(agent->messages);

    for (size_t i = 0; i < agent->schema_count; i++) {
        free(agent->schemas[i].name);
        free(agent->schemas[i].description);
        json_free(agent->schemas[i].parameters_schema);
    }
    free(agent->schemas);

    if (agent->jev) {
        jev_client_free(agent->jev);
        agent->jev = NULL;
    }
    free(agent);
}

/* ==========================================================================
   Phase 1a — persistent parallel subagents.

   T1.1 lands here: the additive schema, fork, inspection, collect and cancel.
   T1.3 (bounded step) and T1.5 (pthread pool) follow in this file; until they
   land those entry points report "not implemented" instead of pretending.
   ========================================================================== */

static char *subagent_dup_text(const unsigned char *txt) {
    return txt ? xstrdup((const char *)txt) : NULL;
}

static bool subagent_exec(BelyaAgent *agent, const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(agent->db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "[subagent] schema: %s (%s)\n", err ? err : "unknown", sql);
        sqlite3_free(err);
        return false;
    }
    return true;
}

static bool subagent_has_column(BelyaAgent *agent, const char *table, const char *column) {
    sqlite3_stmt *st = NULL;
    bool found = false;
    if (sqlite3_prepare_v2(agent->db,
                           "SELECT COUNT(*) FROM pragma_table_info(?1) WHERE name = ?2;",
                           -1, &st, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, column, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) found = sqlite3_column_int(st, 0) > 0;
    sqlite3_finalize(st);
    return found;
}

/* Additive-only upgrade: a DB created by an earlier build gains the column. */
static bool subagent_ensure_column(BelyaAgent *agent, const char *table, const char *column, const char *decl) {
    if (subagent_has_column(agent, table, column)) return true;
    char sql[256];
    snprintf(sql, sizeof(sql), "ALTER TABLE %s ADD COLUMN %s %s;", table, column, decl);
    return subagent_exec(agent, sql);
}

static bool subagent_persist_message(sqlite3 *db, const char *id, long long idx,
                                     const char *role, const char *content,
                                     const char *tool_call_id, const char *tool_calls_json) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO subagent_messages (subagent_id, idx, role, content, "
                           "tool_call_id, tool_calls_json) VALUES (?1, ?2, ?3, ?4, ?5, ?6);",
                           -1, &st, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, idx);
    sqlite3_bind_text(st, 3, role, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, content ? content : "", -1, SQLITE_STATIC);
    if (tool_call_id) sqlite3_bind_text(st, 5, tool_call_id, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 5);
    if (tool_calls_json) sqlite3_bind_text(st, 6, tool_calls_json, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 6);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool subagent_schema_init_locked(BelyaAgent *agent) {
    if (!agent || !agent->db) return false;
    bool ok = subagent_exec(agent,
        "CREATE TABLE IF NOT EXISTS subagents ("
        "  id TEXT PRIMARY KEY,"
        "  parent_session TEXT NOT NULL,"
        "  role TEXT NOT NULL,"
        "  status TEXT NOT NULL DEFAULT 'running',"
        "  task TEXT NOT NULL,"
        "  summary TEXT,"
        "  error TEXT,"
        "  workspace TEXT,"
        "  model TEXT,"
        "  budget_tokens INTEGER DEFAULT 0,"
        "  spent_tokens INTEGER DEFAULT 0,"
        "  steps INTEGER DEFAULT 0,"
        "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
        "  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP"
        ");");
    ok = ok && subagent_exec(agent,
        "CREATE TABLE IF NOT EXISTS subagent_messages ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  subagent_id TEXT NOT NULL,"
        "  idx INTEGER NOT NULL,"
        "  role TEXT NOT NULL,"
        "  content TEXT NOT NULL,"
        "  tool_call_id TEXT,"
        "  tool_calls_json TEXT,"
        "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP"
        ");");
    /* Columns that arrived after the first cut of the schema. */
    ok = ok && subagent_ensure_column(agent, "subagents", "error", "TEXT");
    ok = ok && subagent_ensure_column(agent, "subagents", "steps", "INTEGER DEFAULT 0");
    ok = ok && subagent_ensure_column(agent, "subagents", "workspace", "TEXT");
    ok = ok && subagent_ensure_column(agent, "subagents", "billed_tokens", "INTEGER DEFAULT 0");
    ok = ok && subagent_ensure_column(agent, "subagent_messages", "tool_call_id", "TEXT");
    /* One row per (child, position): a gap or a duplicate is a bug, not data. */
    ok = ok && subagent_exec(agent,
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_subagent_messages_unique "
        "ON subagent_messages(subagent_id, idx);");
    ok = ok && subagent_exec(agent,
        "CREATE INDEX IF NOT EXISTS idx_subagents_status ON subagents(status);");
    /* 1b: artifacts are paths the child produced, with the size at add time. */
    ok = ok && subagent_exec(agent,
        "CREATE TABLE IF NOT EXISTS subagent_artifacts ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  subagent_id TEXT NOT NULL,"
        "  path TEXT NOT NULL,"
        "  bytes INTEGER NOT NULL DEFAULT 0,"
        "  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,"
        "  UNIQUE(subagent_id, path)"
        ");");
    ok = ok && subagent_exec(agent,
        "CREATE INDEX IF NOT EXISTS idx_subagent_artifacts_child "
        "ON subagent_artifacts(subagent_id);");
    return ok;
}

bool belya_subagent_schema_init(BelyaAgent *agent) {
    subagent_lock();
    bool ok = subagent_schema_init_locked(agent);
    subagent_unlock();
    return ok;
}

static void subagent_make_id(char *out, size_t cap) {
    static unsigned int counter = 0;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        ts.tv_sec = time(NULL);
        ts.tv_nsec = 0;
    }
    unsigned int n = __sync_add_and_fetch(&counter, 1);
    snprintf(out, cap, "sa_%08lx%08lx%04x%04x",
             (unsigned long)(ts.tv_sec & 0xffffffffUL),
             (unsigned long)ts.tv_nsec,
             n & 0xffffu,
             (unsigned)(getpid() & 0xffff));
}

/* A short, bounded digest of the parent's context — never the transcript. */
static void subagent_parent_digest(BelyaAgent *parent, char *out, size_t cap) {
    for (size_t i = parent->msg_count; i > 0; i--) {
        const BelyaMessage *m = &parent->messages[i - 1];
        if (m->role && strcmp(m->role, "user") == 0 && m->content && m->content[0]) {
            snprintf(out, cap, "%s", m->content);
            return;
        }
    }
    if (parent->gateway && parent->gateway->model) {
        snprintf(out, cap, "(no parent turn yet; parent model %s)", parent->gateway->model);
    } else {
        snprintf(out, cap, "(no parent context)");
    }
}

/* Serialises the fork transaction on the shared connection (see fork). */
char *belya_subagent_fork(BelyaAgent *parent, const char *role, const char *task, long long budget_tokens) {
    if (!parent || !parent->db || !task || !task[0]) return NULL;
    subagent_lock();
    if (!belya_subagent_schema_init(parent)) {
        subagent_unlock();
        return NULL;
    }

    const char *role_name = (role && role[0]) ? role : "worker";
    long long budget = (budget_tokens > 0) ? budget_tokens : BELYA_SUBAGENT_DEFAULT_BUDGET;

    char id[64];
    subagent_make_id(id, sizeof(id));

    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");

    /* A role manifest, when the parent has one, contributes instructions. */
    BelyaAgentManifest *manifest = belya_agent_get_manifest(parent, role_name);

    char digest[600];
    subagent_parent_digest(parent, digest, sizeof(digest));

    DynString sys = dyn_str_new();
    dyn_str_appendf(&sys, "You are Belya subagent '%s', forked by a parent agent.\n", role_name);
    dyn_str_appendf(&sys, "Task: %s\n", task);
    if (manifest && manifest->instructions && manifest->instructions[0]) {
        dyn_str_appendf(&sys, "\nRole instructions:\n%s\n", manifest->instructions);
    }
    dyn_str_appendf(&sys, "\nWorkspace root: %s\nToken budget: %lld authored tokens (your replies and tool output; prompt re-sends are not charged).\n", cwd, budget);
    dyn_str_appendf(&sys, "Parent context summary: %s\n", digest);
    dyn_str_append(&sys, "\nWork in bounded turns. Use tools when needed, then answer with the result. "
                         "Keep the answer short and factual: the parent reads it, not a human.");
    if (manifest) belya_agent_manifest_free(manifest);

    const char *model = (parent->gateway && parent->gateway->model) ? parent->gateway->model : "";
    const char *session_env = getenv("BELYA_SESSION_ID");
    const char *parent_session = (session_env && session_env[0]) ? session_env : "main";

    sqlite3_stmt *st = NULL;
    /* One transaction for the row plus both messages: atomic (no half-child) and
       one fsync instead of three. The mutex exists because fork writes on the
       parent's connection; two threads cannot hold a transaction on it at once.
       When T1.5 gives each worker its own connection this becomes the DB's job. */
    bool ok = sqlite3_exec(parent->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK;
    if (ok) {
        ok = sqlite3_prepare_v2(parent->db,
            "INSERT INTO subagents (id, parent_session, role, status, task, workspace, model, "
            "budget_tokens, spent_tokens, steps) "
            "VALUES (?1, ?2, ?3, 'running', ?4, ?5, ?6, ?7, 0, 0);",
            -1, &st, NULL) == SQLITE_OK;
    }
    if (ok) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, parent_session, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, role_name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, task, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, cwd, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 6, model, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 7, budget);
        ok = sqlite3_step(st) == SQLITE_DONE;
    } else {
        fprintf(stderr, "[subagent] fork insert prepare failed: %s\n", sqlite3_errmsg(parent->db));
    }
    if (st) sqlite3_finalize(st);

    /* The child's own transcript starts at fork: system prompt, then task. */
    if (ok) ok = subagent_persist_message(parent->db, id, 1, "system", sys.data, NULL, NULL);
    if (ok) ok = subagent_persist_message(parent->db, id, 2, "user", task, NULL, NULL);
    dyn_str_free(&sys);

    if (ok) {
        ok = sqlite3_exec(parent->db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK;
    }
    if (!ok) sqlite3_exec(parent->db, "ROLLBACK;", NULL, NULL, NULL);
    subagent_unlock();

    if (!ok) return NULL;
    return xstrdup(id);
}

BelyaSubagent *belya_subagent_get(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id || !id[0]) return NULL;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "SELECT id, parent_session, role, status, task, summary, error, workspace, model, "
            "budget_tokens, spent_tokens, steps, billed_tokens FROM subagents WHERE id = ?1;",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return NULL;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    BelyaSubagent *sa = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        sa = calloc(1, sizeof(BelyaSubagent));
        if (sa) {
            sa->id = subagent_dup_text(sqlite3_column_text(st, 0));
            sa->parent_session = subagent_dup_text(sqlite3_column_text(st, 1));
            sa->role = subagent_dup_text(sqlite3_column_text(st, 2));
            sa->status = subagent_dup_text(sqlite3_column_text(st, 3));
            sa->task = subagent_dup_text(sqlite3_column_text(st, 4));
            sa->summary = subagent_dup_text(sqlite3_column_text(st, 5));
            sa->error = subagent_dup_text(sqlite3_column_text(st, 6));
            sa->workspace = subagent_dup_text(sqlite3_column_text(st, 7));
            sa->model = subagent_dup_text(sqlite3_column_text(st, 8));
            sa->budget_tokens = sqlite3_column_int64(st, 9);
            sa->spent_tokens = sqlite3_column_int64(st, 10);
            sa->steps = sqlite3_column_int64(st, 11);
            sa->billed_tokens = sqlite3_column_int64(st, 12);
        }
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    return sa;
}

void belya_subagent_free(BelyaSubagent *sa) {
    if (!sa) return;
    free(sa->id);
    free(sa->parent_session);
    free(sa->role);
    free(sa->status);
    free(sa->task);
    free(sa->summary);
    free(sa->error);
    free(sa->workspace);
    free(sa->model);
    free(sa);
}

bool belya_subagent_cancel(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id || !id[0]) return false;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "UPDATE subagents SET status = 'cancelled', updated_at = CURRENT_TIMESTAMP "
            "WHERE id = ?1 AND status IN ('running', 'paused');",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return false;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    size_t changes = (size_t)sqlite3_changes(agent->db);
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    return ok && changes == 1;
}

char *belya_subagent_collect(BelyaAgent *agent, const char *id) {
    BelyaSubagent *sa = belya_subagent_get(agent, id);
    if (!sa) return NULL;
    char *out = NULL;
    if (sa->status && strcmp(sa->status, "done") == 0) {
        out = xstrdup((sa->summary && sa->summary[0]) ? sa->summary : "done: no summary recorded");
    } else if (sa->status && strcmp(sa->status, "failed") == 0) {
        DynString ds = dyn_str_new();
        dyn_str_appendf(&ds, "failed: %s", (sa->error && sa->error[0]) ? sa->error : "unknown reason");
        out = ds.data;
    } else if (sa->status && strcmp(sa->status, "partial") == 0) {
        DynString ds = dyn_str_new();
        dyn_str_appendf(&ds, "partial (%s)%s%s",
                        (sa->error && sa->error[0]) ? sa->error : "unknown reason",
                        (sa->summary && sa->summary[0]) ? ": " : "",
                        (sa->summary && sa->summary[0]) ? sa->summary : "");
        out = ds.data;
    }
    belya_subagent_free(sa);
    return out;
}

char *belya_subagent_list_json(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "SELECT id, parent_session, role, status, task, summary, error, "
            "budget_tokens, spent_tokens, steps, billed_tokens FROM subagents "
            "ORDER BY created_at, rowid;",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return NULL;
    }
    JsonValue *arr = json_create_array();
    while (sqlite3_step(st) == SQLITE_ROW) {
        JsonValue *obj = json_create_object();
        json_obj_add(obj, "id", json_create_string((const char *)sqlite3_column_text(st, 0)));
        json_obj_add(obj, "parent_session", json_create_string((const char *)sqlite3_column_text(st, 1)));
        json_obj_add(obj, "role", json_create_string((const char *)sqlite3_column_text(st, 2)));
        json_obj_add(obj, "status", json_create_string((const char *)sqlite3_column_text(st, 3)));
        json_obj_add(obj, "task", json_create_string((const char *)sqlite3_column_text(st, 4)));
        const unsigned char *summary = sqlite3_column_text(st, 5);
        if (summary) json_obj_add(obj, "summary", json_create_string((const char *)summary));
        const unsigned char *error = sqlite3_column_text(st, 6);
        if (error) json_obj_add(obj, "error", json_create_string((const char *)error));
        json_obj_add(obj, "budget_tokens", json_create_number((double)sqlite3_column_int64(st, 7)));
        json_obj_add(obj, "spent_tokens", json_create_number((double)sqlite3_column_int64(st, 8)));
        json_obj_add(obj, "steps", json_create_number((double)sqlite3_column_int64(st, 9)));
        json_obj_add(obj, "billed_tokens", json_create_number((double)sqlite3_column_int64(st, 10)));
        json_arr_add(arr, obj);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    char *out = json_serialize(arr);
    json_free(arr);
    return out;
}

/* ==========================================================================
   T1.3 / T1.6 — one bounded turn on the child's own harness, persisted per step.

   A step is: budget gate -> one model turn -> execute its tool calls on the
   child's harness -> persist the assistant message, every tool result and the
   row update in ONE transaction. The child's history is replayed from SQLite
   when a run opens, so a step never depends on in-memory state.
   ========================================================================== */

#define BELYA_SUBAGENT_MAX_TURNS 50
#define BELYA_SUBAGENT_MAX_TOOLS_PER_TURN 8
#define BELYA_SUBAGENT_TOOL_RESULT_LIMIT 8000
#define BELYA_SUBAGENT_COMPACT_AT_TOKENS 16000
#define BELYA_SUBAGENT_TOOL_TOKENS_CAP 2000
#define BELYA_SUBAGENT_WRAPUP_MAX_CHARS 2000

typedef struct {
    char *tool_call_id;
    char *name;
    char *content;
} SubagentObservation;

typedef struct {
    BelyaAgent *agent;
    BelyaHarness *harness;
    ModelGateway *gateway;
    sqlite3 *db;          /* this child's own connection when the DB is a file */
    bool own_db;
    BelyaSubagent *row;
    BelyaHarness *saved_active;
    long long last_prompt_tokens;
} SubagentRuntime;

static long long subagent_next_idx(sqlite3 *db, const char *id) {
    sqlite3_stmt *st = NULL;
    long long next = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT COALESCE(MAX(idx), 0) + 1 FROM subagent_messages WHERE subagent_id = ?1;",
            -1, &st, NULL) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) next = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return next;
}

static char *subagent_message_text(sqlite3 *db, const char *id, long long idx) {
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT content FROM subagent_messages WHERE subagent_id = ?1 AND idx = ?2;",
            -1, &st, NULL) != SQLITE_OK) {
        return NULL;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, idx);
    if (sqlite3_step(st) == SQLITE_ROW) {
        out = subagent_dup_text(sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return out;
}

/* A cancel must win: a row the parent marked 'cancelled' is never rewritten by
   the runtime. Returns false when nothing was updated (cancelled or unknown),
   which is how the run loop learns to stop instead of resurrecting the child. */
static bool subagent_update_row(sqlite3 *db, const char *id, const char *status,
                                const char *summary, const char *error,
                                long long spent, long long steps, long long billed) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE subagents SET status = ?2, summary = ?3, error = ?4, spent_tokens = ?5, "
            "steps = ?6, billed_tokens = ?7, updated_at = CURRENT_TIMESTAMP "
            "WHERE id = ?1 AND status <> 'cancelled';",
            -1, &st, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, status, -1, SQLITE_TRANSIENT);
    if (summary) sqlite3_bind_text(st, 3, summary, -1, SQLITE_TRANSIENT);
    else sqlite3_bind_null(st, 3);
    if (error) sqlite3_bind_text(st, 4, error, -1, SQLITE_TRANSIENT);
    else sqlite3_bind_null(st, 4);
    sqlite3_bind_int64(st, 5, spent);
    sqlite3_bind_int64(st, 6, steps);
    sqlite3_bind_int64(st, 7, billed);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    bool applied = ok && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    return applied;
}

/* The row's current status, read fresh from the database. NULL when unknown. */
static char *subagent_row_status(sqlite3 *db, const char *id) {
    if (!db || !id || !id[0]) return NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT status FROM subagents WHERE id = ?1;", -1, &st, NULL) != SQLITE_OK) {
        return NULL;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *txt = sqlite3_column_text(st, 0);
        if (txt) out = xstrdup((const char *)txt);
    }
    sqlite3_finalize(st);
    return out;
}

/* Rebuild the child's conversation from SQLite (idx 1 is already the agent's
   system prompt). tool_calls are restored so the next API call stays valid. */
static size_t subagent_replay_messages(sqlite3 *db, BelyaAgent *child, const char *id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT idx, role, content, tool_call_id, tool_calls_json FROM subagent_messages "
            "WHERE subagent_id = ?1 ORDER BY idx ASC;",
            -1, &st, NULL) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    size_t replayed = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        long long idx = sqlite3_column_int64(st, 0);
        if (idx <= 1) continue;   /* system prompt is owned by the runtime */
        const char *role = (const char *)sqlite3_column_text(st, 1);
        const char *content = (const char *)sqlite3_column_text(st, 2);
        const char *tcid = (const char *)sqlite3_column_text(st, 3);
        const char *tcjson = (const char *)sqlite3_column_text(st, 4);
        belya_agent_add_message(child, role ? role : "user", content ? content : "");
        BelyaMessage *m = &child->messages[child->msg_count - 1];
        if (tcid && tcid[0]) {
            free(m->tool_call_id);
            m->tool_call_id = xstrdup(tcid);
        }
        if (tcjson && tcjson[0]) {
            JsonValue *arr = json_parse(tcjson);
            if (arr && arr->type == JSON_ARRAY && arr->u.array.count > 0) {
                m->tool_call_count = arr->u.array.count;
                m->tool_calls = calloc(m->tool_call_count, sizeof(ModelParsedToolCall));
                if (m->tool_calls) {
                    for (size_t k = 0; k < m->tool_call_count; k++) {
                        JsonValue *o = arr->u.array.items[k];
                        const char *tid = json_obj_get_str(o, "id");
                        const char *tname = json_obj_get_str(o, "name");
                        const char *targs = json_obj_get_str(o, "arguments");
                        m->tool_calls[k].id = xstrdup(tid ? tid : "");
                        m->tool_calls[k].name = xstrdup(tname ? tname : "");
                        m->tool_calls[k].arguments_json = xstrdup(targs ? targs : "{}");
                    }
                } else {
                    m->tool_call_count = 0;
                }
            }
            if (arr) json_free(arr);
        }
        replayed++;
    }
    sqlite3_finalize(st);
    return replayed;
}

static char *subagent_tool_calls_json(const ModelGatewayResponse *resp) {
    JsonValue *arr = json_create_array();
    for (size_t i = 0; i < resp->tool_call_count; i++) {
        JsonValue *o = json_create_object();
        const ModelParsedToolCall *tc = &resp->tool_calls[i];
        json_obj_add(o, "id", json_create_string(tc->id ? tc->id : ""));
        json_obj_add(o, "name", json_create_string(tc->name ? tc->name : ""));
        json_obj_add(o, "arguments", json_create_string(tc->arguments_json ? tc->arguments_json : "{}"));
        json_arr_add(arr, o);
    }
    char *out = json_serialize(arr);
    json_free(arr);
    return out;
}

/* A child gets its own connection so its transactions never join the parent's.
   In-memory databases cannot be shared across connections, so those fall back to
   the parent handle under the write mutex. */
static sqlite3 *subagent_open_connection(BelyaAgent *parent) {
    if (!parent->db_path[0] || strcmp(parent->db_path, ":memory:") == 0) return NULL;
    sqlite3 *db = NULL;
    if (sqlite3_open(parent->db_path, &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 5000);
    return db;
}

static SubagentRuntime *subagent_runtime_open(BelyaAgent *parent, const char *id) {
    if (!parent || !parent->db || !parent->gateway || !id || !id[0]) return NULL;

    BelyaSubagent *row = belya_subagent_get(parent, id);
    if (!row) return NULL;
    if (!row->status || strcmp(row->status, "running") != 0) {
        belya_subagent_free(row);
        return NULL;
    }

    sqlite3 *own_db = subagent_open_connection(parent);
    sqlite3 *db = own_db ? own_db : parent->db;

    char *sys = subagent_message_text(db, id, 1);
    if (!sys) {
        if (own_db) sqlite3_close(own_db);
        belya_subagent_free(row);
        return NULL;
    }

    const char *model = (row->model && row->model[0]) ? row->model : parent->gateway->model;
    ModelGateway *gw = model_gateway_init(parent->gateway->endpoint, parent->gateway->api_key, model);
    if (!gw) {
        free(sys);
        if (own_db) sqlite3_close(own_db);
        belya_subagent_free(row);
        return NULL;
    }
    gw->streaming = false;
    gw->max_retries = 0;
    /* Same transport as the parent, so the test seam and any custom
       chat_complete keep working for children. */
    gw->chat_complete = parent->gateway->chat_complete;

    BelyaAgent *child = belya_agent_init(gw, ":memory:", sys);
    free(sys);
    if (!child) {
        model_gateway_free(gw);
        if (own_db) sqlite3_close(own_db);
        belya_subagent_free(row);
        return NULL;
    }

    SubagentRuntime *rt = calloc(1, sizeof(SubagentRuntime));
    if (!rt) {
        belya_agent_free(child);
        model_gateway_free(gw);
        if (own_db) sqlite3_close(own_db);
        belya_subagent_free(row);
        return NULL;
    }
    rt->agent = child;
    rt->gateway = gw;
    rt->db = db;
    rt->own_db = (own_db != NULL);
    rt->row = row;
    rt->saved_active = belya_harness_get_active();
    rt->last_prompt_tokens = 0;
    /* Role "worker" keeps the full tool set but skips the agent mesh: every
       harness would otherwise bind the same /tmp/belya_almaz_mesh.sock and two
       parallel children would collide. */
    rt->harness = belya_harness_init_bounded(child, NULL, "worker");
    if (!rt->harness) {
        belya_harness_set_active(rt->saved_active);
        belya_agent_free(child);
        model_gateway_free(gw);
        if (own_db) sqlite3_close(own_db);
        belya_subagent_free(row);
        free(rt);
        return NULL;
    }
    subagent_replay_messages(db, child, id);
    return rt;
}

static void subagent_runtime_close(SubagentRuntime *rt) {
    if (!rt) return;
    /* belya_harness_free() frees the agent it was handed: never free both. */
    if (rt->harness) belya_harness_free(rt->harness);
    else if (rt->agent) belya_agent_free(rt->agent);
    belya_harness_set_active(rt->saved_active);
    if (rt->gateway) model_gateway_free(rt->gateway);
    if (rt->own_db && rt->db) sqlite3_close(rt->db);
    belya_subagent_free(rt->row);
    free(rt);
}

static void subagent_apply_status(SubagentRuntime *rt, const char *status,
                                  const char *summary, const char *error) {
    free(rt->row->status);
    rt->row->status = xstrdup(status ? status : "running");
    free(rt->row->summary);
    rt->row->summary = summary ? xstrdup(summary) : NULL;
    free(rt->row->error);
    rt->row->error = error ? xstrdup(error) : NULL;
}

/* Assistant message + tool results + row update, atomically. */
static bool subagent_commit_step(sqlite3 *db, bool shared_connection, const char *id,
                                 const char *assistant_content, const char *assistant_tcs,
                                 SubagentObservation *obs, size_t obs_count,
                                 const char *status, const char *summary, const char *error,
                                 long long spent, long long steps, long long billed) {
    /* A dedicated connection has its own transaction; only the fallback path
       (in-memory DB) shares one with the parent and needs the lock. */
    if (shared_connection) pthread_mutex_lock(&g_subagent_write_lock);
    bool ok = sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK;
    long long idx = ok ? subagent_next_idx(db, id) : 0;
    if (ok && idx <= 0) ok = false;
    if (ok && (assistant_content || assistant_tcs)) {
        ok = subagent_persist_message(db, id, idx, "assistant",
                                      assistant_content ? assistant_content : "",
                                      NULL, assistant_tcs);
        idx++;
    }
    for (size_t i = 0; ok && i < obs_count; i++) {
        ok = subagent_persist_message(db, id, idx, "tool", obs[i].content,
                                      obs[i].tool_call_id, NULL);
        idx++;
    }
    if (ok) ok = subagent_update_row(db, id, status, summary, error, spent, steps, billed);
    if (ok && sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) ok = false;
    if (!ok) sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    if (shared_connection) pthread_mutex_unlock(&g_subagent_write_lock);
    return ok;
}

/* Run one tool call on the child's harness. Recursion is refused here as well as
   in the tool layer, so a child can never fork its own children. */
static char *subagent_run_tool(SubagentRuntime *rt, const ModelParsedToolCall *tc) {
    if (!tc || !tc->name || !tc->name[0]) return xstrdup("Error: malformed tool call.");
    if (strcmp(tc->name, "spawn_subagent") == 0 || strcmp(tc->name, "dispatch_agent") == 0) {
        return xstrdup("Tool not available in subagent sandbox.");
    }
    BelyaToolCallback cb = NULL;
    for (size_t i = 0; i < rt->harness->tool_count; i++) {
        if (rt->harness->tools[i].name && strcmp(rt->harness->tools[i].name, tc->name) == 0) {
            cb = rt->harness->tools[i].callback;
            break;
        }
    }
    if (!cb) return xstrdup("Tool not available in subagent sandbox.");

    JsonValue *args = tc->arguments_json ? json_parse(tc->arguments_json) : NULL;
    if (!args || args->type != JSON_OBJECT) {
        if (args) json_free(args);
        args = json_create_object();
    }
    char *out = cb(rt->agent, args);
    json_free(args);
    if (!out) return xstrdup("(no output)");
    if (strlen(out) > BELYA_SUBAGENT_TOOL_RESULT_LIMIT) out[BELYA_SUBAGENT_TOOL_RESULT_LIMIT] = '\0';
    return out;
}

static void subagent_observations_free(SubagentObservation *obs, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(obs[i].tool_call_id);
        free(obs[i].name);
        free(obs[i].content);
    }
}

/* Attempt one wrap-up turn for an exhausted child. The response is used as the
   summary; the turn is not charged to the budget. */
static char *subagent_wrapup_summary(SubagentRuntime *rt, const char *reason) {
    const char *instruction =
        "Provide a plain summary (max 120 words) of what was completed, "
        "what was not, and which files changed. Do not use any tools.";
    ModelGatewayResponse resp = belya_agent_step_forced_text(rt->agent, instruction);
    char *summary = NULL;
    if (resp.content && resp.content[0]) {
        summary = xstrdup(resp.content);
        if (strlen(summary) > BELYA_SUBAGENT_WRAPUP_MAX_CHARS)
            summary[BELYA_SUBAGENT_WRAPUP_MAX_CHARS] = '\0';
    }
    model_gateway_response_free(&resp);

    /* Fallback: last assistant message in the in-memory history. */
    if (!summary) {
        for (size_t i = rt->agent->msg_count; i > 0; i--) {
            const BelyaMessage *m = &rt->agent->messages[i - 1];
            if (m->role && strcmp(m->role, "assistant") == 0 && m->content && m->content[0]) {
                summary = xstrdup(m->content);
                if (strlen(summary) > BELYA_SUBAGENT_WRAPUP_MAX_CHARS)
                    summary[BELYA_SUBAGENT_WRAPUP_MAX_CHARS] = '\0';
                break;
            }
        }
    }

    if (!summary) {
        char fallback[256];
        snprintf(fallback, sizeof(fallback),
                 "stopped: %s after %lld turns; no summary produced",
                 reason, rt->row->steps);
        summary = xstrdup(fallback);
    }

    return summary;
}

static int subagent_runtime_step(SubagentRuntime *rt) {
    BelyaSubagent *row = rt->row;
    char reason[192];

    /* A cancel stops the child at this boundary: no new turn starts, and the
       budget is not burned on work the parent already abandoned. */
    {
        char *live = subagent_row_status(rt->db, row->id);
        if (live && strcmp(live, "cancelled") == 0) {
            free(live);
            subagent_apply_status(rt, "cancelled", NULL, "cancelled by the parent");
            return 0;
        }
        free(live);
    }

    /* Budget gate before the turn: a child never starts one it cannot afford. */
    if (row->budget_tokens > 0 && row->spent_tokens >= row->budget_tokens) {
        snprintf(reason, sizeof(reason), "token budget exhausted (%lld of %lld tokens)",
                 row->spent_tokens, row->budget_tokens);
        char *summary = subagent_wrapup_summary(rt, reason);
        if (!subagent_commit_step(rt->db, !rt->own_db, row->id, NULL, NULL, NULL, 0,
                                  "partial", summary, reason,
                                  row->spent_tokens, row->steps, row->billed_tokens)) {
            free(summary);
            return -1;
        }
        subagent_apply_status(rt, "partial", summary, reason);
        free(summary);
        return 0;
    }
    if (row->steps >= BELYA_SUBAGENT_MAX_TURNS) {
        snprintf(reason, sizeof(reason), "step cap reached (%d turns)", BELYA_SUBAGENT_MAX_TURNS);
        char *summary = subagent_wrapup_summary(rt, reason);
        if (!subagent_commit_step(rt->db, !rt->own_db, row->id, NULL, NULL, NULL, 0,
                                  "partial", summary, reason,
                                  row->spent_tokens, row->steps, row->billed_tokens)) {
            free(summary);
            return -1;
        }
        subagent_apply_status(rt, "partial", summary, reason);
        free(summary);
        return 0;
    }

    /* Compaction: if the previous prompt was large and the child has many
       messages, compact in-memory history (never touch the DB transcript). */
    if (rt->last_prompt_tokens >= BELYA_SUBAGENT_COMPACT_AT_TOKENS &&
        rt->agent->msg_count > 10) {
        belya_agent_compact_history(rt->agent, 8);
        rt->last_prompt_tokens = 0;
        fprintf(stderr, "[subagent] compacted %s history -> %zu msgs\n",
                row->id, rt->agent->msg_count);
    }

    ModelGatewayResponse resp = belya_agent_step(rt->agent);
    bool has_calls = resp.has_tool_call && resp.tool_call_count > 0;

    /* Track prompt_tokens for compaction on the next turn. */
    rt->last_prompt_tokens = (long long)resp.prompt_tokens;

    if (!has_calls && (!resp.content || !resp.content[0])) {
        model_gateway_response_free(&resp);
        const char *why = "model returned no content";
        if (!subagent_commit_step(rt->db, !rt->own_db, row->id, NULL, NULL, NULL, 0,
                                  "failed", NULL, why,
                                  row->spent_tokens, row->steps, row->billed_tokens)) {
            return -1;
        }
        subagent_apply_status(rt, "failed", NULL, why);
        return -1;
    }

    /* New accounting: spent = completion_tokens + tool-output tokens */
    long long tool_tokens = 0;
    long long steps = row->steps + 1;
    char *tcs = has_calls ? subagent_tool_calls_json(&resp) : NULL;

    SubagentObservation obs[BELYA_SUBAGENT_MAX_TOOLS_PER_TURN];
    size_t obs_count = 0;
    memset(obs, 0, sizeof(obs));
    if (has_calls) {
        size_t limit = resp.tool_call_count < BELYA_SUBAGENT_MAX_TOOLS_PER_TURN
                       ? resp.tool_call_count : BELYA_SUBAGENT_MAX_TOOLS_PER_TURN;
        for (size_t i = 0; i < limit; i++) {
            char *result = subagent_run_tool(rt, &resp.tool_calls[i]);
            belya_agent_add_tool_result(rt->agent, resp.tool_calls[i].id,
                                        resp.tool_calls[i].name, result);
            obs[obs_count].tool_call_id = xstrdup(resp.tool_calls[i].id ? resp.tool_calls[i].id : "");
            obs[obs_count].name = xstrdup(resp.tool_calls[i].name ? resp.tool_calls[i].name : "");
            obs[obs_count].content = xstrdup(result ? result : "");   /* owned by obs */
            obs_count++;
            /* Tool-output tokens: min(strlen, TOOL_RESULT_LIMIT) / 4, capped at TOOL_TOKENS_CAP */
            size_t rlen = result ? strlen(result) : 0;
            if (rlen > BELYA_SUBAGENT_TOOL_RESULT_LIMIT)
                rlen = BELYA_SUBAGENT_TOOL_RESULT_LIMIT;
            long long tt = (long long)(rlen / 4);
            if (tt > BELYA_SUBAGENT_TOOL_TOKENS_CAP)
                tt = BELYA_SUBAGENT_TOOL_TOKENS_CAP;
            tool_tokens += tt;
            free(result);
        }
    }

    long long spent = row->spent_tokens + (long long)resp.completion_tokens + tool_tokens;
    long long billed = row->billed_tokens + (long long)(resp.prompt_tokens + resp.completion_tokens);

    const char *status = "running";
    const char *error = NULL;
    char *summary = NULL;
    if (!has_calls) {
        status = "done";
        summary = xstrdup(resp.content ? resp.content : "");
    } else if (row->budget_tokens > 0 && spent >= row->budget_tokens) {
        /* Post-turn crossing: persist the exhausted turn, set partial with
           a wrap-up summary (not charged to the budget). */
        snprintf(reason, sizeof(reason), "token budget exhausted (%lld of %lld tokens)",
                 spent, row->budget_tokens);
        char *wrapup = subagent_wrapup_summary(rt, reason);
        bool committed = subagent_commit_step(rt->db, !rt->own_db, row->id,
                                              resp.content, tcs, obs, obs_count,
                                              "partial", wrapup, reason,
                                              spent, steps, billed);
        subagent_observations_free(obs, obs_count);
        free(tcs);
        model_gateway_response_free(&resp);
        if (!committed) {
            free(wrapup);
            return -1;
        }
        rt->row->spent_tokens = spent;
        rt->row->steps = steps;
        rt->row->billed_tokens = billed;
        subagent_apply_status(rt, "partial", wrapup, reason);
        free(wrapup);
        return 0;
    }

    bool committed = subagent_commit_step(rt->db, !rt->own_db, row->id,
                                          resp.content, tcs, obs, obs_count,
                                          status, summary, error,
                                          spent, steps, billed);
    subagent_observations_free(obs, obs_count);
    free(tcs);
    model_gateway_response_free(&resp);
    if (!committed) {
        free(summary);
        return -1;
    }

    rt->row->spent_tokens = spent;
    rt->row->steps = steps;
    rt->row->billed_tokens = billed;
    subagent_apply_status(rt, status, summary, error);
    free(summary);
    return strcmp(status, "running") == 0 ? 1 : 0;
}

int belya_subagent_step(BelyaAgent *parent, const char *id) {
    SubagentRuntime *rt = subagent_runtime_open(parent, id);
    if (!rt) return -1;
    int rc = subagent_runtime_step(rt);
    subagent_runtime_close(rt);
    return rc;
}

/* ---- Phase 1c.1: liveness registry -------------------------------------
   "Who owns a runtime for this child right now?" A refcount per id, so the
   starter and the runner can both hold it without a false "already live" in the
   window between pthread_create() and the thread body. */
#define BELYA_LIVE_SLOTS 16

static pthread_mutex_t g_live_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_live_ids[BELYA_LIVE_SLOTS][96];
static int g_live_refs[BELYA_LIVE_SLOTS];
static size_t g_bg_running;

static void live_acquire(const char *id) {
    if (!id || !id[0]) return;
    pthread_mutex_lock(&g_live_lock);
    for (size_t i = 0; i < BELYA_LIVE_SLOTS; i++) {
        if (g_live_refs[i] > 0 && strcmp(g_live_ids[i], id) == 0) {
            g_live_refs[i]++;
            pthread_mutex_unlock(&g_live_lock);
            return;
        }
    }
    for (size_t i = 0; i < BELYA_LIVE_SLOTS; i++) {
        if (g_live_refs[i] == 0) {
            snprintf(g_live_ids[i], sizeof(g_live_ids[i]), "%s", id);
            g_live_refs[i] = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_live_lock);
}

static void live_release(const char *id) {
    if (!id || !id[0]) return;
    pthread_mutex_lock(&g_live_lock);
    for (size_t i = 0; i < BELYA_LIVE_SLOTS; i++) {
        if (g_live_refs[i] > 0 && strcmp(g_live_ids[i], id) == 0) {
            if (--g_live_refs[i] == 0) g_live_ids[i][0] = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&g_live_lock);
}

bool belya_subagent_is_live(const char *id) {
    if (!id || !id[0]) return false;
    bool live = false;
    pthread_mutex_lock(&g_live_lock);
    for (size_t i = 0; i < BELYA_LIVE_SLOTS; i++) {
        if (g_live_refs[i] > 0 && strcmp(g_live_ids[i], id) == 0) { live = true; break; }
    }
    pthread_mutex_unlock(&g_live_lock);
    return live;
}

size_t belya_subagent_background_count(void) {
    pthread_mutex_lock(&g_live_lock);
    size_t n = g_bg_running;
    pthread_mutex_unlock(&g_live_lock);
    return n;
}

bool belya_subagent_run(BelyaAgent *parent, const char *id) {
    live_acquire(id);
    SubagentRuntime *rt = subagent_runtime_open(parent, id);
    if (!rt) {
        live_release(id);
        return false;
    }
    int rc = 1;
    while (rc == 1) rc = subagent_runtime_step(rt);
    bool done = (rc == 0) && rt->row->status && strcmp(rt->row->status, "done") == 0;
    subagent_runtime_close(rt);
    live_release(id);
    return done;
}

/* T1.5 — bounded pool. Workers claim the next id atomically, so a child that
   fails does not stall the queue. Returns true only when every child finished
   `done`. */
typedef struct {
    BelyaAgent *parent;
    const char *const *ids;
    size_t count;
    size_t next;
    size_t completed;
    size_t failures;
} SubagentPool;

static void *subagent_pool_worker(void *ud) {
    SubagentPool *pool = (SubagentPool *)ud;
    for (;;) {
        size_t i = __sync_fetch_and_add(&pool->next, 1);
        if (i >= pool->count) break;
        bool ok = belya_subagent_run(pool->parent, pool->ids[i]);
        __sync_fetch_and_add(&pool->completed, 1);
        if (!ok) __sync_fetch_and_add(&pool->failures, 1);
    }
    return NULL;
}

bool belya_subagent_run_parallel(BelyaAgent *parent, const char *const *ids, size_t count, size_t max_parallel) {
    if (!parent || !parent->db || !ids || count == 0) return false;

    size_t workers = (max_parallel == 0) ? 1 : max_parallel;
    if (workers > BELYA_SUBAGENT_MAX_PARALLEL) workers = BELYA_SUBAGENT_MAX_PARALLEL;
    if (workers > count) workers = count;

    SubagentPool pool;
    memset(&pool, 0, sizeof(pool));
    pool.parent = parent;
    pool.ids = ids;
    pool.count = count;

    if (workers <= 1) {
        subagent_pool_worker(&pool);
        return pool.failures == 0 && pool.completed == count;
    }

    pthread_t *threads = calloc(workers, sizeof(pthread_t));
    if (!threads) return false;
    size_t started = 0;
    for (size_t i = 0; i < workers; i++) {
        if (pthread_create(&threads[i], NULL, subagent_pool_worker, &pool) != 0) break;
        started++;
    }
    for (size_t i = 0; i < started; i++) pthread_join(threads[i], NULL);
    /* If a thread could not start, drain the remaining ids on this thread
       instead of silently reporting success for work nobody ran. */
    subagent_pool_worker(&pool);
    free(threads);
    return pool.failures == 0 && pool.completed == count;
}

/* ==========================================================================
   Phase 1b — durability (T1.7-T1.10): a child outlives the process.
   ========================================================================== */

static bool subagent_child_exists(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id || !id[0]) return false;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db, "SELECT 1 FROM subagents WHERE id=?1;", -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return false;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    bool exists = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    return exists;
}

static bool subagent_exec_param(sqlite3 *db, const char *sql, const char *param) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, param, -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

/* T1.7: paused -> running, and only that. A running child already has a live
   runtime (two owners would duplicate turns); terminal children stay terminal. */
bool belya_subagent_resume(BelyaAgent *agent, const char *id) {
    if (!subagent_child_exists(agent, id)) return false;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    bool ok = sqlite3_prepare_v2(agent->db,
            "UPDATE subagents SET status='running', updated_at=CURRENT_TIMESTAMP "
            "WHERE id=?1 AND status='paused';", -1, &st, NULL) == SQLITE_OK;
    size_t changed = 0;
    if (ok) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        changed = (size_t)sqlite3_changes(agent->db);
    }
    if (st) sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    if (!ok || changed != 1) return false;

    /* Prove the transcript can actually be loaded before claiming the child is
       runnable: a broken child must stay paused, not become a zombie "running"
       row that no runtime owns and that only a reboot would clean up. */
    SubagentRuntime *runtime = subagent_runtime_open(agent, id);
    if (!runtime) {
        pthread_mutex_lock(&g_subagent_write_lock);
        ok = subagent_exec_param(agent->db,
                "UPDATE subagents SET status='paused' WHERE id=?1 AND status='running';", id);
        pthread_mutex_unlock(&g_subagent_write_lock);
        if (!ok) fprintf(stderr, "[subagent] resume revert failed for %s\n", id);
        return false;
    }
    subagent_runtime_close(runtime);
    return true;
}

/* T1.8: a "running" row at boot means the process died mid-turn. Pausing keeps
   the work resumable instead of pretending it is still alive. */
size_t belya_subagent_sweep_orphans(BelyaAgent *agent) {
    if (!agent || !agent->db) return 0;
    pthread_mutex_lock(&g_subagent_write_lock);
    bool ok = sqlite3_exec(agent->db,
            "UPDATE subagents SET status='paused', updated_at=CURRENT_TIMESTAMP "
            "WHERE status='running';", NULL, NULL, NULL) == SQLITE_OK;
    size_t swept = ok ? (size_t)sqlite3_changes(agent->db) : 0;
    pthread_mutex_unlock(&g_subagent_write_lock);
    if (!ok) fprintf(stderr, "[subagent] orphan sweep failed\n");
    return swept;
}

/* T1.9: children are deleted last, so their messages and artifacts are gone
   before the row disappears — no message or artifact may outlive its child. */
size_t belya_subagent_gc(BelyaAgent *agent, long long older_than_seconds) {
    if (!agent || !agent->db) return 0;
    if (older_than_seconds < 0) older_than_seconds = 0;

    char cutoff[64];
    snprintf(cutoff, sizeof(cutoff), "-%lld seconds", older_than_seconds);

    /* Terminal states only. Cancelled is included: it can never be resumed, so
       leaving it behind accumulates transcripts nobody will ever read. */
    static const char *where =
        "status IN ('done','failed','cancelled','partial') AND updated_at < datetime('now', ?1)";

    char sql[512];
    size_t collected = 0;
    pthread_mutex_lock(&g_subagent_write_lock);
    bool ok = sqlite3_exec(agent->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK;

    snprintf(sql, sizeof(sql),
             "DELETE FROM subagent_artifacts WHERE subagent_id IN "
             "(SELECT id FROM subagents WHERE %s);", where);
    if (ok) ok = subagent_exec_param(agent->db, sql, cutoff);

    snprintf(sql, sizeof(sql),
             "DELETE FROM subagent_messages WHERE subagent_id IN "
             "(SELECT id FROM subagents WHERE %s);", where);
    if (ok) ok = subagent_exec_param(agent->db, sql, cutoff);

    snprintf(sql, sizeof(sql), "DELETE FROM subagents WHERE %s;", where);
    if (ok) {
        ok = subagent_exec_param(agent->db, sql, cutoff);
        if (ok) collected = (size_t)sqlite3_changes(agent->db);
    }

    if (ok && sqlite3_exec(agent->db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) ok = false;
    if (!ok) sqlite3_exec(agent->db, "ROLLBACK;", NULL, NULL, NULL);
    pthread_mutex_unlock(&g_subagent_write_lock);
    if (!ok) fprintf(stderr, "[subagent] gc failed\n");
    return collected;
}

static long long subagent_now_mono(void);

/* The boot sequence: pause whatever the dead process left running, then collect
   terminal children, then possibly auto-resume paused children, then set the
   GC timer so the first timed tick is one full interval later. */
BelyaSubagentBootReport belya_subagent_boot(BelyaAgent *agent) {
    BelyaSubagentBootReport report = {0, 0, 0, 0};
    if (!agent || !agent->db) return report;
    report.swept = belya_subagent_sweep_orphans(agent);
    report.collected = belya_subagent_gc(agent, BELYA_SUBAGENT_GC_DEFAULT_SECONDS);

    agent->subagent_last_gc_mono = subagent_now_mono();

    /* Opt-in auto-resume: BELYA_SUBAGENT_AUTO_RESUME=<n>, clamped to [0, MAX_PARALLEL]. */
    const char *env = getenv("BELYA_SUBAGENT_AUTO_RESUME");
    size_t max_resume = 0;
    if (env) {
        long val = strtol(env, NULL, 10);
        if (val > 0) {
            max_resume = (size_t)val;
            if (max_resume > BELYA_SUBAGENT_MAX_PARALLEL)
                max_resume = BELYA_SUBAGENT_MAX_PARALLEL;
        }
    }

    if (max_resume > 0) {
        /* Collect ids first, then run — never hold write lock while running. */
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(agent->db,
                "SELECT id FROM subagents WHERE status='paused' ORDER BY updated_at ASC LIMIT ?1;",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)max_resume);
            /* Collect into a simple array. */
            size_t cap = max_resume > 0 ? max_resume : 1;
            char **ids = calloc(cap, sizeof(char *));
            size_t n_ids = 0;
            while (sqlite3_step(st) == SQLITE_ROW && n_ids < cap) {
                const unsigned char *txt = sqlite3_column_text(st, 0);
                if (txt) ids[n_ids++] = xstrdup((const char *)txt);
            }
            sqlite3_finalize(st);

            for (size_t i = 0; i < n_ids; i++) {
                if (belya_subagent_resume_and_run(agent, ids[i]))
                    report.resumed++;
                else
                    report.resume_failed++;
                free(ids[i]);
            }
            free(ids);
        } else {
            sqlite3_finalize(st);
        }
    }

    return report;
}

/* T1.9: artifacts are paths plus a size measured now. A missing file is
   refused: the table must never claim what is not there. */
bool belya_subagent_add_artifact(BelyaAgent *agent, const char *id, const char *path) {
    if (!agent || !agent->db || !id || !id[0] || !path || !path[0]) return false;
    struct stat sb;
    if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode)) return false;
    if (!subagent_child_exists(agent, id)) return false;

    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    bool ok = sqlite3_prepare_v2(agent->db,
            "INSERT INTO subagent_artifacts (subagent_id, path, bytes) VALUES (?1, ?2, ?3) "
            "ON CONFLICT(subagent_id, path) DO UPDATE SET bytes=excluded.bytes;",
            -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, path, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)sb.st_size);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    if (st) sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    return ok;
}

char *belya_subagent_artifacts_json(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id) return NULL;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "SELECT path, bytes FROM subagent_artifacts WHERE subagent_id=?1 ORDER BY id;",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return NULL;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    JsonValue *arr = json_create_array();
    while (sqlite3_step(st) == SQLITE_ROW) {
        JsonValue *obj = json_create_object();
        json_obj_add(obj, "path", json_create_string((const char *)sqlite3_column_text(st, 0)));
        json_obj_add(obj, "bytes", json_create_number((double)sqlite3_column_int64(st, 1)));
        json_arr_add(arr, obj);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    char *out = json_serialize(arr);
    json_free(arr);
    return out;
}

/* One rendered line for one row: "<id> · <role> · <status> · <spent>/<budget> tokens · <snippet>\n" */
static void subagent_format_line(char *line, size_t line_sz, const char *id, const char *role,
                                 const char *status, long long spent, long long budget,
                                 long long billed, const char *task) {
    char snippet[49];
    size_t k = 0;
    for (const char *p = task ? task : ""; *p && k < sizeof(snippet) - 1; p++) {
        snippet[k++] = (*p == '\n' || *p == '\r' || *p == '\t') ? ' ' : *p;
    }
    snippet[k] = '\0';
    snprintf(line, line_sz, "%s · %s · %s · tok %lld/%lld (billed %lld) · %s\n",
             id ? id : "?", role ? role : "?", status ? status : "?",
             spent, budget, billed, snippet);
}

/* T1.10: one line per child, newest first. The id is printed in full so the
   line can be fed straight back to check/collect/cancel. */
char *belya_subagent_agents_report(BelyaAgent *agent) {
    if (!agent || !agent->db) return NULL;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "SELECT id, role, status, spent_tokens, budget_tokens, task, "
            "billed_tokens FROM subagents "
            "ORDER BY created_at DESC, rowid DESC;", -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return NULL;
    }
    DynString out = dyn_str_new();
    size_t count = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(st, 0);
        const char *role = (const char *)sqlite3_column_text(st, 1);
        const char *status = (const char *)sqlite3_column_text(st, 2);
        long long spent = sqlite3_column_int64(st, 3);
        long long budget = sqlite3_column_int64(st, 4);
        const char *task = (const char *)sqlite3_column_text(st, 5);
        long long billed = sqlite3_column_int64(st, 6);

        char line[640];
        subagent_format_line(line, sizeof(line), id, role, status, spent, budget, billed, task);
        dyn_str_append(&out, line);
        count++;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    if (count == 0) dyn_str_append(&out, "No subagents.\n");
    char *report = xstrdup(out.data ? out.data : "");
    dyn_str_free(&out);
    return report;
}

/* Phase 1c: subagent_status_of returns xstrdup'd status, NULL when unknown. */
static char *subagent_status_of(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id || !id[0]) return NULL;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "SELECT status FROM subagents WHERE id = ?1;",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return NULL;
    }
    sqlite3_bind_text(st, 1, id, -1, SQLITE_STATIC);
    char *status = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *txt = sqlite3_column_text(st, 0);
        if (txt) status = xstrdup((const char *)txt);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    return status;
}

/* ---- Phase 1c.1: background execution for wait=false ------------------- */

typedef struct {
    BelyaAgent *parent;
    char id[96];
} SubagentBgJob;

static void *subagent_bg_main(void *ud) {
    SubagentBgJob *job = (SubagentBgJob *)ud;
    /* belya_subagent_run() holds its own liveness ref for the duration. */
    belya_subagent_run(job->parent, job->id);
    pthread_mutex_lock(&g_live_lock);
    if (g_bg_running > 0) g_bg_running--;
    pthread_mutex_unlock(&g_live_lock);
    live_release(job->id);       /* the ref taken by start_background() */
    free(job);
    return NULL;
}

bool belya_subagent_start_background(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id || !id[0]) return false;

    /* Only a "running" child can be executed, and only by one owner. */
    char *status = subagent_status_of(agent, id);
    if (!status || strcmp(status, "running") != 0) {
        free(status);
        return false;
    }
    free(status);
    if (belya_subagent_is_live(id)) return false;

    pthread_mutex_lock(&g_live_lock);
    if (g_bg_running >= BELYA_SUBAGENT_BG_MAX) {
        pthread_mutex_unlock(&g_live_lock);
        return false;
    }
    g_bg_running++;
    pthread_mutex_unlock(&g_live_lock);

    /* Take the ref before the thread exists: no window where the child looks
       stranded while its thread is already on the way. */
    live_acquire(id);

    SubagentBgJob *job = calloc(1, sizeof(*job));
    if (!job) {
        live_release(id);
        pthread_mutex_lock(&g_live_lock); g_bg_running--; pthread_mutex_unlock(&g_live_lock);
        return false;
    }
    job->parent = agent;
    snprintf(job->id, sizeof(job->id), "%s", id);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc = pthread_create(&th, &attr, subagent_bg_main, job);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(job);
        live_release(id);
        pthread_mutex_lock(&g_live_lock); g_bg_running--; pthread_mutex_unlock(&g_live_lock);
        return false;
    }
    return true;
}

/* Wait for in-flight background children. Tests and shutdown must call this
   before freeing the parent agent, otherwise a thread outlives its SQLite/gateway. */
bool belya_subagent_background_drain(int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    int waited = 0;
    for (;;) {
        if (belya_subagent_background_count() == 0) return true;
        if (waited >= timeout_ms) return false;
        struct timespec ts = {0, 10 * 1000 * 1000};   /* 10 ms */
        nanosleep(&ts, NULL);
        waited += 10;
    }
}

/* Adopt a "running" row that nobody owns and run it. Never two owners: an id
   that is already live is refused, because two runtimes on one transcript
   duplicate turns. */
bool belya_subagent_run_stranded(BelyaAgent *agent, const char *id) {
    if (!agent || !agent->db || !id || !id[0]) return false;
    char *status = subagent_status_of(agent, id);
    if (!status || strcmp(status, "running") != 0) {
        free(status);
        return false;
    }
    free(status);
    if (belya_subagent_is_live(id)) return false;
    return belya_subagent_run(agent, id);
}

/* Phase 1c: paged view, one page of the subagent table. */
bool belya_subagent_agents_page(BelyaAgent *agent, size_t page, size_t per_page,
                                BelyaSubagentAgentsPage *out) {
    if (!agent || !agent->db || !out) return false;
    if (per_page == 0) per_page = BELYA_SUBAGENT_AGENTS_PER_PAGE;

    /* Count */
    sqlite3_stmt *st = NULL;
    size_t total = 0;
    pthread_mutex_lock(&g_subagent_write_lock);
    if (sqlite3_prepare_v2(agent->db,
            "SELECT COUNT(*) FROM subagents;",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return false;
    }
    if (sqlite3_step(st) == SQLITE_ROW) {
        total = (size_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);

    size_t pages = (total == 0) ? 1 : (total + per_page - 1) / per_page;
    if (page < 1) page = 1;
    if (page > pages) page = pages;

    out->total = total;
    out->page = page;
    out->pages = pages;
    out->text = NULL;

    if (total == 0) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        out->text = xstrdup("No subagents.\n");
        return true;
    }

    size_t offset = (page - 1) * per_page;

    if (sqlite3_prepare_v2(agent->db,
            "SELECT id, role, status, spent_tokens, budget_tokens, task, "
            "billed_tokens FROM subagents "
            "ORDER BY created_at DESC, rowid DESC LIMIT ?2 OFFSET ?3;",
            -1, &st, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&g_subagent_write_lock);
        return false;
    }
    sqlite3_bind_int64(st, 2, (sqlite3_int64)per_page);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)offset);

    DynString out_ds = dyn_str_new();
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(st, 0);
        const char *role = (const char *)sqlite3_column_text(st, 1);
        const char *status = (const char *)sqlite3_column_text(st, 2);
        long long spent = sqlite3_column_int64(st, 3);
        long long budget = sqlite3_column_int64(st, 4);
        const char *task = (const char *)sqlite3_column_text(st, 5);
        long long billed = sqlite3_column_int64(st, 6);

        char line[640];
        subagent_format_line(line, sizeof(line), id, role, status, spent, budget, billed, task);
        dyn_str_append(&out_ds, line);
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_subagent_write_lock);
    out->text = out_ds.data ? xstrdup(out_ds.data) : xstrdup("");
    dyn_str_free(&out_ds);
    return true;
}

void  belya_subagent_agents_page_free(BelyaSubagentAgentsPage *page) {
    if (!page) return;
    if (page->text) free(page->text);
    memset(page, 0, sizeof(*page));
}

/* Resume a paused child and run it to a terminal state in the SAME call. */
bool belya_subagent_resume_and_run(BelyaAgent *agent, const char *id) {
    if (!agent || !id || !id[0]) return false;
    if (!belya_subagent_resume(agent, id)) return false;   /* paused -> running, transcript proven */
    bool done = belya_subagent_run(agent, id);
    if (!done) {
        /* run() marks done/failed itself; if it could not even start, the row is
           still "running" with no owner — put it back where resume found it. */
        char *status = subagent_status_of(agent, id);
        if (status && strcmp(status, "running") == 0) {
            pthread_mutex_lock(&g_subagent_write_lock);
            bool ok = subagent_exec_param(agent->db,
                    "UPDATE subagents SET status='paused' WHERE id=?1 AND status='running';", id);
            pthread_mutex_unlock(&g_subagent_write_lock);
            if (!ok) fprintf(stderr, "[subagent] resume_and_run revert failed for %s\n", id);
        }
        free(status);
    }
    return done;
}

/* Monotonic clock. */
long long belya_agent_monotonic_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec + (long long)(ts.tv_nsec / 1000000000LL);
}

static long long subagent_now_mono(void) {
    return belya_agent_monotonic_now();
}

/* Rate-limited GC. */
size_t belya_subagent_maybe_gc(BelyaAgent *agent, long long now_mono, long long interval_seconds) {
    if (!agent || !agent->db) return 0;
    if (interval_seconds <= 0) interval_seconds = BELYA_SUBAGENT_GC_INTERVAL_SECONDS;
    if (agent->subagent_last_gc_mono > 0 && now_mono - agent->subagent_last_gc_mono < interval_seconds)
        return 0;
    agent->subagent_last_gc_mono = now_mono;
    return belya_subagent_gc(agent, BELYA_SUBAGENT_GC_DEFAULT_SECONDS);
}
