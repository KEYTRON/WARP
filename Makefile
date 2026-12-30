CC      = gcc
CFLAGS  = -O2 -Wall -std=c11 -D_GNU_SOURCE -Wno-unused-const-variable
LDFLAGS = -lcurl
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

SRC_DIR = src
SRCS    = $(SRC_DIR)/main.c \
          $(SRC_DIR)/json.c \
          $(SRC_DIR)/crypto.c \
          $(SRC_DIR)/download.c \
          $(SRC_DIR)/store.c \
          $(SRC_DIR)/links.c \
          $(SRC_DIR)/deps.c \
          $(SRC_DIR)/users.c \
          $(SRC_DIR)/index.c \
          $(SRC_DIR)/platform.c \
          $(SRC_DIR)/target.c \
          $(SRC_DIR)/commands.c \
          $(SRC_DIR)/sysyaml.c \
          $(SRC_DIR)/repo.c \
          $(SRC_DIR)/delta.c \
          $(SRC_DIR)/p2p.c \
          $(SRC_DIR)/stats.c \
          $(SRC_DIR)/versions.c \
          $(SRC_DIR)/license.c \
          $(SRC_DIR)/sha256.c \
          $(SRC_DIR)/nodecert.c \
          $(SRC_DIR)/vendor/monocypher.c \
          $(SRC_DIR)/vendor/monocypher-ed25519.c

OBJS    = $(SRCS:.c=.o)
TARGET  = warp

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS)
	@echo "Built: $(TARGET)"
	@strip $(TARGET) 2>/dev/null || true

$(SRC_DIR)/%.o: $(SRC_DIR)/%.c $(SRC_DIR)/warp.h
	$(CC) $(CFLAGS) -c $< -o $@

INIT_DIR = init

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/warp

install-service:
	@chmod +x $(INIT_DIR)/install-service.sh
	$(INIT_DIR)/install-service.sh seed

install-volunteer:
	@chmod +x $(INIT_DIR)/install-service.sh
	$(INIT_DIR)/install-service.sh volunteer

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/warp

clean:
	rm -f $(OBJS) $(TARGET)
