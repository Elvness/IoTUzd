CC      := gcc
CFLAGS  := -Wall -Wextra -Werror -std=c11 -O2
LDFLAGS := -lmosquitto -lcjson -lm -lpthread

TARGET  := iot_monitor
SRC     := iot_monitor.c

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

test: $(TARGET)
	./$(TARGET) -u

clean:
	rm -f $(TARGET)
