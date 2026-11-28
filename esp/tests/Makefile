CJSON_DIR := ../managed_components/espressif__cjson/cJSON
CC ?= cc
# Upstream cJSON uses sprintf, deprecated by recent macOS SDK headers.
CFLAGS := -std=gnu11 -Wall -Wextra -Werror -Wno-deprecated-declarations -g -fsanitize=address,undefined
TARGET := /tmp/esp-football-test-espn

.PHONY: test
test:
	$(CC) $(CFLAGS) -I../main -I$(CJSON_DIR) test_espn_data.c ../main/espn_data.c $(CJSON_DIR)/cJSON.c -lm -o $(TARGET)
	$(TARGET) $(CAPTURES)
