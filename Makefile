CC      = gcc
CFLAGS  = -std=c11 -Wall -Wextra -Wpedantic -O2 -g \
          -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L \
          -Iinclude
LDFLAGS =

SRC_DIR   = src
BUILD_DIR = build

DAEMON_SRCS = boot.c cgroup.c config.c deps.c ipc.c log.c main.c \
              process.c registry.c service.c signal_handler.c watchman.c

CTL_SRCS    = servmanctl.c log.c

DAEMON_OBJS = $(addprefix $(BUILD_DIR)/, $(DAEMON_SRCS:.c=.o))
CTL_OBJS    = $(addprefix $(BUILD_DIR)/, $(CTL_SRCS:.c=.o))

all: servmand servmanctl

servmand: $(DAEMON_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

servmanctl: $(CTL_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

# Pattern rule for building objects inside build/
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c include/servman.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf $(BUILD_DIR) servmand servmanctl

.PHONY: all clean