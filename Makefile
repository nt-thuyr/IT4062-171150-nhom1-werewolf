CC = gcc
CPPFLAGS += -Iinclude
CFLAGS ?= -std=c11 -Wall -Wextra
BUILD_DIR := build
COMMON_SOURCE := src/common/protocol.c
COMMON_HEADERS := include/net_config.h include/protocol.h
CLIENT_SOURCES := src/client/main.c src/client/lobby.c src/client/commands.c \
                  src/client/connection.c src/client/display.c src/client/game.c \
                  src/client/tui.c
CLIENT_HEADERS := include/client/lobby.h include/client/tui.h src/client/client_internal.h
CLIENT_LDLIBS ?= -lncursesw
PYTHON ?= python3
GCOV ?= gcov
GAME_TEST := $(BUILD_DIR)/test_game
GAME_NIGHT_TEST := $(BUILD_DIR)/test_game_night
GAME_WIN_TEST := $(BUILD_DIR)/test_game_win
GAME_DAY_TEST := $(BUILD_DIR)/test_game_day
GAME_LEAVE_TEST := $(BUILD_DIR)/test_game_leave
SERVER_SESSION_TEST := $(BUILD_DIR)/test_server_session
CLIENT_STATE_TEST := $(BUILD_DIR)/test_client_state

.PHONY: all clean test-game test-server test-client coverage coverage-clean

all: $(BUILD_DIR)/server $(BUILD_DIR)/client

$(BUILD_DIR)/server: src/server/main.c src/server/session.c include/server/session.h src/server/lobby.c include/server/lobby.h src/server/game.c include/server/game.h $(COMMON_SOURCE) $(COMMON_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD_DIR)/client: $(CLIENT_SOURCES) $(CLIENT_HEADERS) $(COMMON_SOURCE) $(COMMON_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS) $(CLIENT_LDLIBS)

$(GAME_TEST): tests/game.c src/server/game.c include/server/game.h include/protocol.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $(BUILD_DIR)/game_test.o tests/game.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(BUILD_DIR)/game_test.o src/server/game.c $(LDLIBS)

$(GAME_NIGHT_TEST): tests/game_night.c src/server/game.c include/server/game.h include/protocol.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(GAME_WIN_TEST): tests/game_win.c src/server/game.c include/server/game.h include/protocol.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(GAME_DAY_TEST): tests/game_day.c src/server/game.c include/server/game.h include/protocol.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(GAME_LEAVE_TEST): tests/game_leave.c src/server/game.c include/server/game.h include/protocol.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(SERVER_SESSION_TEST): tests/server_session.c src/server/session.c src/server/lobby.c src/server/game.c include/server/session.h include/server/lobby.h include/server/game.h $(COMMON_SOURCE) $(COMMON_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ tests/server_session.c src/server/lobby.c src/server/game.c $(COMMON_SOURCE) $(LDLIBS)

test-game: $(GAME_TEST) $(GAME_NIGHT_TEST) $(GAME_WIN_TEST) $(GAME_DAY_TEST) $(GAME_LEAVE_TEST)
	./$(GAME_TEST)
	./$(GAME_NIGHT_TEST)
	./$(GAME_WIN_TEST)
	./$(GAME_DAY_TEST)
	./$(GAME_LEAVE_TEST)

test-server: $(SERVER_SESSION_TEST)
	./$(SERVER_SESSION_TEST)

$(CLIENT_STATE_TEST): tests/client_state.c $(filter-out src/client/main.c,$(CLIENT_SOURCES)) $(CLIENT_HEADERS) $(COMMON_SOURCE) $(COMMON_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS) $(CLIENT_LDLIBS)

test-client: $(CLIENT_STATE_TEST)
	./$(CLIENT_STATE_TEST)

$(BUILD_DIR):
	mkdir -p $@

clean:
	$(RM) $(BUILD_DIR)/server $(BUILD_DIR)/client $(GAME_TEST) $(GAME_NIGHT_TEST) $(GAME_WIN_TEST) $(GAME_DAY_TEST) $(GAME_LEAVE_TEST) $(SERVER_SESSION_TEST) $(CLIENT_STATE_TEST) $(BUILD_DIR)/game_test.o

# Python integration tests use ./build/server and ./build/client. Remove the
# instrumented binaries afterwards so a regular make cannot reuse them.
coverage: coverage-clean
	@set -e; trap '$(MAKE) -C "$(CURDIR)" clean' EXIT; \
	$(MAKE) -B all test-game test-server test-client CFLAGS="$(CFLAGS) -O0 -g --coverage -fprofile-abs-path" LDFLAGS="$(LDFLAGS) --coverage"; \
	status=0; for test in lobby server_game client_admin client_game client_tui performance; do \
		PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -u tests/$$test.py || status=1; \
	done; \
	GCOV="$(GCOV)" PYTHONDONTWRITEBYTECODE=1 $(PYTHON) tests/coverage.py; \
	exit $$status

coverage-clean: clean
	$(RM) $(BUILD_DIR)/*.gcda $(BUILD_DIR)/*.gcno $(BUILD_DIR)/coverage/*.gcov $(BUILD_DIR)/coverage/*.gcov.json.gz $(BUILD_DIR)/coverage/gcov.txt $(BUILD_DIR)/coverage/uncovered.txt
