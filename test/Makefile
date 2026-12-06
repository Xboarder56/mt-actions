# Native build of the mt-actions test host.
CJSON_DIR ?= $(HOME)/.platformio/packages/framework-espidf/components/json/cJSON
CC ?= cc
CFLAGS ?= -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter

build/mta_host: mta_host.c ../src/*.c ../include/*.h
	mkdir -p build
	$(CC) $(CFLAGS) -I../include -I$(CJSON_DIR) ../src/*.c mta_host.c $(CJSON_DIR)/cJSON.c -o $@

clean:
	rm -rf build

# Firmware-only paths (RTOS event lock/queue, driver instances, permissions) via a pthread shim.
build/fwtest: firmware_paths_test.c rtos_shim.h ../src/*.c ../include/*.h
	mkdir -p build
	$(CC) $(CFLAGS) -DMTA_RTOS_SHIM='"rtos_shim.h"' -I. -I../include -I$(CJSON_DIR) ../src/*.c firmware_paths_test.c $(CJSON_DIR)/cJSON.c -lpthread -o $@

fwtest: build/fwtest

# The same with the load arena (MTA_LOAD_ARENA=1), which is off by default.
build/fwtest_arena: firmware_paths_test.c rtos_shim.h ../src/*.c ../include/*.h
	mkdir -p build
	$(CC) $(CFLAGS) -DMTA_LOAD_ARENA=1 -DMTA_RTOS_SHIM='"rtos_shim.h"' -I. -I../include -I$(CJSON_DIR) ../src/*.c firmware_paths_test.c $(CJSON_DIR)/cJSON.c -lpthread -o $@

fwtest-arena: build/fwtest_arena

# mta_host with the RTOS event lock/queue enabled (pthread shim), for firmware-faithful replays.
build/mta_host_rtos: mta_host.c rtos_shim.h ../src/*.c ../include/*.h
	mkdir -p build
	$(CC) $(CFLAGS) -DMTA_RTOS_SHIM='"rtos_shim.h"' -I. -I../include -I$(CJSON_DIR) ../src/*.c mta_host.c $(CJSON_DIR)/cJSON.c -lpthread -o $@

# The part-by-part loader against the whole-tree loader (stream_test.c), with every allocation
# counted: the sources are built with malloc and friends renamed (stream_alloc.h).
STREAM_RENAMES = -Dmalloc=st_malloc -Dcalloc=st_calloc -Drealloc=st_realloc -Dfree=st_free -Dstrdup=st_strdup -include $(CURDIR)/stream_alloc.h
STREAM_SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined

build/streamtest build/streamtest_arena: stream_test.c stream_alloc.c stream_alloc.h ../src/*.c ../include/*.h
	rm -rf $@.o && mkdir -p $@.o
	cd $@.o && $(CC) $(CFLAGS) $(STREAM_SAN) $(STREAM_FLAGS) $(STREAM_RENAMES) -I$(CURDIR)/../include -I$(CJSON_DIR) -c $(CURDIR)/../src/*.c $(CURDIR)/stream_test.c $(CJSON_DIR)/cJSON.c
	$(CC) $(CFLAGS) $(STREAM_SAN) -c stream_alloc.c -o $@.o/stream_alloc.o
	$(CC) $(CFLAGS) $(STREAM_SAN) $@.o/*.o -lm -o $@

build/streamtest_arena: STREAM_FLAGS = -DMTA_LOAD_ARENA=1

streamtest: build/streamtest
streamtest-arena: build/streamtest_arena
