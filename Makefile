CC      := gcc
CFLAGS  := -std=c2x -Wall -Wextra -Wpedantic -Wvla -Werror -g -Iinclude -MMD -MP
BUILD   := build
SRCS    := $(wildcard src/*.c)
OBJS    := $(SRCS:src/%.c=$(BUILD)/%.o)
TARGET  := $(BUILD)/plantsense

LIB_OBJS  := $(filter-out $(BUILD)/main.o,$(OBJS))
TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(TEST_SRCS:tests/%.c=$(BUILD)/tests/%)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/tests/%: tests/%.c $(LIB_OBJS) | $(BUILD)/tests
	$(CC) $(CFLAGS) $< $(LIB_OBJS) -o $@

# Mechanism D storage harness (experiments/d_storage): not part of plain make.
D_DIR     := experiments/d_storage
D_BUILD   := $(BUILD)/d_storage
D_CORE    := $(D_BUILD)/dbench_core.o
DBENCH    := $(BUILD)/dbench

experiments: $(DBENCH)

$(DBENCH): $(D_BUILD)/dbench.o $(D_CORE) $(LIB_OBJS)
	$(CC) $(CFLAGS) $^ -o $@

$(D_BUILD)/%.o: $(D_DIR)/%.c | $(D_BUILD)
	$(CC) $(CFLAGS) -I$(D_DIR) -c $< -o $@

# tests/test_dbench*.c link the harness core and run build/dbench.
D_TESTS   := $(filter $(BUILD)/tests/test_dbench%,$(TEST_BINS))
$(D_TESTS): $(BUILD)/tests/%: tests/%.c $(D_CORE) $(LIB_OBJS) | $(BUILD)/tests $(DBENCH)
	$(CC) $(CFLAGS) -I$(D_DIR) $< $(D_CORE) $(LIB_OBJS) -o $@

test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do $$t; done

$(BUILD) $(BUILD)/tests $(D_BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d) $(TEST_BINS:=.d) $(wildcard $(D_BUILD)/*.d)

.PHONY: all clean test experiments
