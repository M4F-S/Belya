CC = gcc
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    DEAD_STRIP = -Wl,-dead_strip
else
    DEAD_STRIP = -Wl,--gc-sections
endif
CFLAGS = -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -O2 -ffunction-sections -fdata-sections -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700

# Provenance compiled into the artifact. A SHA in a sidecar file describes what
# someone intended to deploy; this one describes what is running (--version).
BUILD_SHA := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)
BUILD_DATE := $(shell date -u +%Y-%m-%d)
PROVENANCE := -DBELYA_BUILD_SHA=\"$(BUILD_SHA)\" -DBELYA_BUILD_DATE=\"$(BUILD_DATE)\"
CFLAGS += $(PROVENANCE)

# Debian/Ubuntu ship libcurl's headers under the multiarch triplet
# (/usr/include/x86_64-linux-gnu/curl/curl.h), not /usr/include/curl. Without
# this the host build says "curl/curl.h: No such file" while the package is
# installed, which pushed every verification into a container.
MULTIARCH := $(shell $(CC) -print-multiarch 2>/dev/null)
CPPFLAGS += $(if $(MULTIARCH),-I/usr/include/$(MULTIARCH))
LIBS = $(DEAD_STRIP) -lcurl -lsqlite3 -lpthread

# chat_socket.h ships a stub BelyaHarness for its standalone tests; inside this
# repo the real belya_harness.h types must be used instead.
CFLAGS += -DBELYA_HARNESS_INTEGRATION

SRCS = linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c permissions.c sandbox.c telegram_render.c telegram_adapter.c belya_channel.c belya_company.c terminal_tui.c lsp_client.c agent_mesh.c secrets_keystore.c chat_socket.c chat_bridge_adapter.c build_info.c main.c
OBJS = $(SRCS:.c=.o)
BUILD_DIR = build
TARGET = $(BUILD_DIR)/belya
DEPLOY_BIN = belya
DEPLOY_SVC = belya
DEPLOY_RESTART = systemctl restart $(DEPLOY_SVC)
DEPLOY_META = tools/deploy_meta.sh

TEST_SRCS = linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c permissions.c sandbox.c telegram_render.c telegram_adapter.c belya_channel.c belya_company.c terminal_tui.c lsp_client.c agent_mesh.c secrets_keystore.c chat_socket.c chat_bridge_adapter.c build_info.c test_suite.c
TEST_TARGET = belya_test
LOOP_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_agent_loop.c
LOOP_TARGET = build/test_agent_loop
PERMS_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_permissions.c
PERMS_TARGET = build/test_permissions
MCP_HTTP_TEST_TARGET = build/test_mcp_http

BENCHMARK_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) benchmark_runner.c
BENCHMARK_TARGET = belya_benchmark

SIM_SRCS = linenoise.c minijson.c minifrontmatter.c mcp_client.c mcp_http.c jev_client.c model_adapter.c belya_agent.c belya_harness.c permissions.c sandbox.c telegram_render.c telegram_adapter.c belya_channel.c belya_company.c terminal_tui.c lsp_client.c agent_mesh.c secrets_keystore.c chat_socket.c chat_bridge_adapter.c company_simulation.c
SIM_TARGET = company_simulation

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TARGET): $(OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LIBS)

%.o: %.c $(wildcard *.h)
	$(CC) $(CFLAGS) -c $< -o $@

test: guard-non-root $(TEST_TARGET) $(MCP_HTTP_TEST_TARGET)
	./$(TEST_TARGET)
	./$(MCP_HTTP_TEST_TARGET)

# Root-run builds in the shared workspace leave root-owned __pycache__ and
# binaries behind. The service user then cannot write them, and a valid Python
# file is reported as a syntax error. Refuse root on a plain host; CI runners
# and the verification image set CI=true and are allowed through.
guard-non-root:
	@if [ "$$(id -u)" = "0" ] && [ ! -e /.dockerenv ] && [ -z "$$CI" ] && [ "$(ALLOW_ROOT_TESTS)" != "1" ]; then \
	  echo "[test] REFUSED: running as root outside CI." >&2; \
	  echo "[test] Root-owned artifacts break the suite for the service user." >&2; \
	  echo "[test] Run 'make test' as the workspace owner instead." >&2; \
	  exit 1; \
	fi

$(MCP_HTTP_TEST_TARGET): mcp_http_selftest.c mcp_http.c mcp_client.c minijson.c mcp_http.h mcp_client.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ mcp_http_selftest.c mcp_http.c mcp_client.c minijson.c $(LIBS)

$(TEST_TARGET): $(TEST_SRCS)
	$(CC) $(CFLAGS) -o $@ $(TEST_SRCS) $(LIBS)

# Authorisation table tests: permission_classify() is pure; the gate is checked
# against a real harness in both permission modes.
test-retry: $(TARGET)
	BELYA_BIN=$$(pwd)/$(BUILD_DIR)/belya python3 tests/test_retry.py

test-sandbox: | $(BUILD_DIR)
	$(CC) -Wall -Wextra -Werror -O1 -std=c99 -D_POSIX_C_SOURCE=200809L -I. -o $(BUILD_DIR)/test_sandbox tests/test_sandbox.c sandbox.c
	./$(BUILD_DIR)/test_sandbox

COMPACT_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_compaction.c

test-compaction: | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $(BUILD_DIR)/test_compaction $(COMPACT_SRCS) $(LIBS)
	./$(BUILD_DIR)/test_compaction

test-perms: $(PERMS_TARGET)
	./$(PERMS_TARGET)

$(PERMS_TARGET): $(PERMS_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(PERMS_SRCS) $(LIBS)

# First real loop test: drives belya_agent_step() against a scripted model.
test-mock:
	python3 tests/test_mock_server.py

# Telegram markdown -> HTML renderer (pure function).
test-tgrender: | $(BUILD_DIR)
	$(CC) -Wall -Wextra -Werror -O1 -std=c99 -o $(BUILD_DIR)/test_telegram_render tests/test_telegram_render.c telegram_render.c
	./$(BUILD_DIR)/test_telegram_render

# Telegram send path against a local fake Bot API (asserts the wire payload).
TGSEND_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_telegram_send.c
TGSEND_TARGET = build/test_telegram_send

test-tgsend: $(TGSEND_TARGET)
	@sh tests/run_tgsend.sh

$(TGSEND_TARGET): $(TGSEND_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(TGSEND_SRCS) $(LIBS)

# Exercises every registered tool through the real binary using a scripted model.
# Scheduler contract: a job's schedule decides when it fires (regression for
# cron_tick firing far-future jobs immediately).
test-cron: $(TARGET)
	$(CC) $(CFLAGS) -I. -o $(BUILD_DIR)/test_cron tests/test_cron.c $$(ls *.o | grep -v '^main.o$$') $(LIBS)
	./$(BUILD_DIR)/test_cron

# Phase 5a: --dump-prompt must reproduce a recorded turn without a model call,
# without touching the session DB, and deterministically across runs.
test-dumpprompt: $(TARGET)
	BELYA_BIN=$$(pwd)/$(TARGET) python3 tests/test_dump_prompt.py

test-tools: $(TARGET)
	@BELYA_BIN=./$(TARGET) python3 tests/tool_probe.py ./$(TARGET) bash read_file write_file list_dir search_files git_status

# Ephemeral port + readiness probe: the fixed 18081 with a blind sleep 0.8 made
# this fail whenever anything else on the host used that port.
test-loop: $(LOOP_TARGET)
	@port=$$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()'); \
	  python3 tests/mock_model_server.py --port $$port --script tests/loop_script.json & \
	  pid=$$!; \
	  for i in $$(seq 1 60); do \
	    if python3 -c "import socket,sys;s=socket.socket();s.settimeout(0.2);sys.exit(0 if s.connect_ex(('127.0.0.1',$$port))==0 else 1)"; then break; fi; \
	    sleep 0.1; \
	  done; \
	  MODEL_MOCK_URL=http://127.0.0.1:$$port/v1/chat/completions ./$(LOOP_TARGET); \
	  rc=$$?; kill $$pid 2>/dev/null; wait $$pid 2>/dev/null; exit $$rc

$(LOOP_TARGET): $(LOOP_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(LOOP_SRCS) $(LIBS)

benchmark: $(BENCHMARK_TARGET) $(TARGET)
	./$(BENCHMARK_TARGET)

arena: benchmark

# Task benchmark (Phase 0): real binary, fixtures, stats-json.
# Not part of `verify` - it spends model tokens. BENCH=all for the full set.
BENCH ?= fast
bench: $(TARGET)
	python3 bench/run_bench.py --bin ./$(TARGET) --tasks $(BENCH) --out bench/latest.json

$(BENCHMARK_TARGET): $(BENCHMARK_SRCS)
	$(CC) $(CFLAGS) -o $@ $(BENCHMARK_SRCS) $(LIBS)

sim: $(SIM_TARGET)
	./$(SIM_TARGET)

$(SIM_TARGET): $(SIM_SRCS)
	$(CC) $(CFLAGS) -o $@ $(SIM_SRCS) $(LIBS)

test_asan: $(TEST_SRCS)
	$(CC) $(PROVENANCE) $(CPPFLAGS) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -g -fsanitize=address,undefined -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -DBELYA_HARNESS_INTEGRATION -o belya_test_asan $(TEST_SRCS) $(LIBS)
	./belya_test_asan

ADV_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_company_adversarial.c
ADV_TARGET = $(BUILD_DIR)/test_company_adversarial

CRUCIBLE_SRCS = $(filter-out test_suite.c,$(TEST_SRCS)) tests/test_crucible_adversarial.c
CRUCIBLE_TARGET = $(BUILD_DIR)/test_crucible_adversarial

test-company-adv: $(ADV_TARGET)
	./$(ADV_TARGET)

$(ADV_TARGET): $(ADV_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(ADV_SRCS) $(LIBS)

test-company-adv-asan: $(ADV_SRCS) | $(BUILD_DIR)
	$(CC) $(PROVENANCE) $(CPPFLAGS) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -g -fsanitize=address,undefined -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -I. -o $(BUILD_DIR)/test_company_adversarial_asan $(ADV_SRCS) $(LIBS)
	./$(BUILD_DIR)/test_company_adversarial_asan

test-crucible: $(CRUCIBLE_TARGET)
	./$(CRUCIBLE_TARGET)

$(CRUCIBLE_TARGET): $(CRUCIBLE_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I. -o $@ $(CRUCIBLE_SRCS) $(LIBS)

test-crucible-asan: $(CRUCIBLE_SRCS) | $(BUILD_DIR)
	$(CC) $(PROVENANCE) $(CPPFLAGS) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -g -fsanitize=address,undefined -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -I. -o $(BUILD_DIR)/test_crucible_adversarial_asan $(CRUCIBLE_SRCS) $(LIBS)
	./$(BUILD_DIR)/test_crucible_adversarial_asan

# deploy: publish the built artifact to the path the service actually runs, respecting the
# immutable flag, and restart ONLY when the content really changed (H3/H4).
deploy: $(TARGET)
	@set -e; \
	if [ -e "$(DEPLOY_BIN)" ] && cmp -s "$(TARGET)" "$(DEPLOY_BIN)"; then \
	  echo "[deploy] $(DEPLOY_BIN) already matches $(TARGET) - no restart needed"; \
	else \
	  if [ -e "$(DEPLOY_BIN)" ] && ! chattr -i "$(DEPLOY_BIN)" 2>/dev/null; then \
	    echo "[deploy] REFUSED: cannot clear the immutable flag on $(DEPLOY_BIN)." >&2; \
	    echo "[deploy] Publishing is an OPERATOR action: the service runs without" >&2; \
	    echo "[deploy] CAP_LINUX_IMMUTABLE, so an agent cannot swap the running binary." >&2; \
	    echo "[deploy] Nothing was changed. Run make deploy as root outside the service." >&2; \
	    exit 1; \
	  fi; \
	  echo "[deploy] installing $(TARGET) -> $(DEPLOY_BIN)"; \
	  if [ -e "$(DEPLOY_BIN)" ]; then \
	    chattr -i "$(DEPLOY_BIN).lkg" 2>/dev/null || true; \
	    cp -a "$(DEPLOY_BIN)" "$(DEPLOY_BIN).lkg"; \
	    chattr +i "$(DEPLOY_BIN).lkg" 2>/dev/null || true; \
	  fi; \
	  install -m 0755 "$(TARGET)" "$(DEPLOY_BIN).new"; \
	  mv -f "$(DEPLOY_BIN).new" "$(DEPLOY_BIN)"; \
	  chattr +i "$(DEPLOY_BIN)" 2>/dev/null || true; \
	  $(DEPLOY_RESTART); \
	fi; \
	./$(DEPLOY_META) "$(CURDIR)"

# deploy-meta: refresh .deploy_meta without touching the binary. Idempotent —
# DEPLOY_SEQ only advances when ACTIVE_SHA actually changed.
deploy-meta:
	@./$(DEPLOY_META) "$(CURDIR)"

# release: the whole ritual in one command - clean build, test gate, then deploy (H4).
release:
	$(MAKE) clean
	$(MAKE) $(TARGET)
	$(MAKE) test ALLOW_ROOT_TESTS=1
	$(MAKE) deploy

clean:
	# NOTE: the deployed artifact is chattr +i and is NOT build output - never rm it here.
	-rm -rf $(BUILD_DIR)
	-rm -f $(OBJS) $(TEST_TARGET) $(BENCHMARK_TARGET) test_*.sqlite* test_sample.txt bench_mem.sqlite* .belya_history

gdrive:
	@./scripts/sync_to_gdrive.sh

.PHONY: all test guard-non-root benchmark arena bench clean gdrive deploy deploy-meta release

# drift-guard
drift:
	python3 tools/drift_check.py

prd-lock:
	python3 tools/drift_check.py --update-lock

# One command for the whole gate, runnable on any host with the dev headers
# (Debian/Ubuntu: libcurl4-openssl-dev libsqlite3-dev) or inside the pinned
# image via Dockerfile.verify. This is what CI should call.
verify: $(TARGET) test test-mock test-perms test-tgrender test-tgsend test-sandbox test-retry test-compaction test-cron test-tools test-dumpprompt test-loop test_asan test-company-adv test-crucible
	@echo "verify: all targets passed"
