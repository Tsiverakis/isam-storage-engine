# ------------------------------------------------------------------
# Usage:
#   make          -> builds ./bin/myisam
#   make test     -> builds ./bin/test_sort (standalone sort tests)
#   make clean    -> removes binaries, object files, and DBs/*
# ------------------------------------------------------------------

SRC_DIR  := src
INC_DIR  := include
LIB_DIR  := lib
OBJ_DIR  := build
BIN_DIR  := bin
DB_DIR   := DBs
TEST_DIR := tests

CC      := gcc
# Use -O0 -g while debugging with GDB/Valgrind; switch to -O2 before submission
CFLAGS  := -Wall -Wextra -g -O0 -I$(INC_DIR)
LDFLAGS := -L$(LIB_DIR) -Wl,-rpath,'$$ORIGIN/../lib'
LDLIBS  := -lbf

TARGET      := $(BIN_DIR)/myisam
TEST_TARGET := $(BIN_DIR)/test_sort

# Shared engine objects (no main)
ENGINE_OBJS := \
	$(OBJ_DIR)/record.o \
	$(OBJ_DIR)/block_records.o \
	$(OBJ_DIR)/hp_file.o \
	$(OBJ_DIR)/isam.o

MYISAM_OBJS := $(ENGINE_OBJS) $(OBJ_DIR)/myisam.o
TEST_OBJS   := $(ENGINE_OBJS) $(OBJ_DIR)/test_sort.o

# Rebuild all objects if any header changes (e.g., ISAM_BUFFERS_FOR_SORTING)
HEADERS := $(wildcard $(INC_DIR)/*.h)

.PHONY: all myisam test clean

all: myisam

myisam: $(TARGET)

test: $(TEST_TARGET)

$(TARGET): $(MYISAM_OBJS) | $(BIN_DIR)
	$(CC) $(CFLAGS) $(MYISAM_OBJS) $(LDFLAGS) $(LDLIBS) -o $@

$(TEST_TARGET): $(TEST_OBJS) | $(BIN_DIR)
	$(CC) $(CFLAGS) $(TEST_OBJS) $(LDFLAGS) $(LDLIBS) -o $@

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c $(HEADERS) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/test_sort.o: $(TEST_DIR)/test_sort.c $(HEADERS) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN_DIR) $(OBJ_DIR):
	mkdir -p $@

clean:
	rm -f $(OBJ_DIR)/*.o $(TARGET) $(TEST_TARGET) $(DB_DIR)/*