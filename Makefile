CC      := gcc
CFLAGS  := -Wall -Wextra -Werror -std=c11 -D_POSIX_C_SOURCE=200809L -pthread -O2 -g -Iinclude
LDFLAGS := -pthread

TARGET  := proxy
SRCS    := $(wildcard src/*.c)
OBJS    := $(SRCS:.c=.o)

.PHONY: all asan tsan test clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

asan:
	$(CC) $(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -o proxy_asan $(SRCS) $(LDFLAGS)

tsan:
	$(CC) $(CFLAGS) -O1 -fsanitize=thread -fno-omit-frame-pointer -o proxy_tsan $(SRCS) $(LDFLAGS)

test: $(TARGET)
	bash tests/test_proxy.sh ./$(TARGET)

clean:
	rm -f $(TARGET) proxy_asan proxy_tsan $(OBJS)
