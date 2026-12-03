#pragma once

#include <infrared.h>
#include <infrared_worker.h>
#include <storage/storage.h>

#define REMOTE_DATA_DIR EXT_PATH("apps_data/apple_tv_remote")
#define REMOTE_IR_MAX_TIMINGS 1024

typedef struct {
    InfraredMessage message;
    uint32_t timings[REMOTE_IR_MAX_TIMINGS];
    size_t count;
    uint32_t frequency;
    float duty_cycle;
} RemoteIrSignal;

typedef struct RemoteIrLibrary RemoteIrLibrary;

bool remote_ir_capture(RemoteIrSignal* signal, const InfraredWorkerSignal* received);
bool remote_ir_load(Storage* storage, const char* path, RemoteIrSignal* signal);
bool remote_ir_config_load(Storage* storage, const char* path, const char* key, RemoteIrSignal* signal);
bool remote_ir_config_save(
    Storage* storage,
    const char* path,
    const char* const* keys,
    const RemoteIrSignal* const* signals,
    size_t count);
void remote_ir_send(const RemoteIrSignal* signal);

RemoteIrLibrary* remote_ir_library_open(Storage* storage, const char* key);
void remote_ir_library_close(RemoteIrLibrary* library);
size_t remote_ir_library_count(const RemoteIrLibrary* library);
bool remote_ir_library_read(RemoteIrLibrary* library, size_t index, RemoteIrSignal* signal);
