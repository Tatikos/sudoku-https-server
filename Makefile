CC       ?= cc
CFLAGS   += -std=c11 -Wall -Wextra -Wpedantic -O2 -D_DEFAULT_SOURCE -Iinclude -pthread -MMD -MP
LDLIBS   := -lssl -lcrypto -pthread

BUILD    := build
MODULES  := config sudoku cache http logger worker
OBJS     := $(MODULES:%=$(BUILD)/%.o)

SERVER   := $(BUILD)/server
CLIENT   := $(BUILD)/client
TESTS    := $(BUILD)/test_main

.PHONY: all server client test dist clean

all: server client

server: $(SERVER)
client: $(CLIENT)

$(SERVER): $(BUILD)/server.o $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(CLIENT): $(BUILD)/client.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TESTS): $(BUILD)/test_main.o $(BUILD)/config.o $(BUILD)/sudoku.o $(BUILD)/cache.o $(BUILD)/http.o
	$(CC) $(LDFLAGS) -o $@ $^

test: $(TESTS)
	./$(TESTS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/client.o: client/client.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/test_main.o: tests/test_main.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

dist:
	chmod +x run.sh client.sh
	tar czf game-engine.tar.gz --transform 's,^,game-engine/,' \
		include src client tests/test_main.c tests/loadtest.py docs/ARCHITECTURE.pdf \
		Makefile run.sh client.sh config.txt README.txt

clean:
	rm -rf $(BUILD) game-engine.tar.gz

-include $(wildcard $(BUILD)/*.d)
