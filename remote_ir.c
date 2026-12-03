#include "remote_ir.h"

#include <flipper_format/flipper_format.h>
#include <flipper_format/flipper_format_i.h>
#include <infrared_transmit.h>
#include <string.h>
#include <toolbox/stream/stream.h>

#define REMOTE_IR_FORMAT "Apple TV Remote IR"
#define TV_CONFIG_FORMAT "Apple TV Remote Config"
#define REMOTE_IR_VERSION 2
#define REMOTE_IR_FREQUENCY 38000
#define REMOTE_IR_DUTY_CYCLE 0.33f
#define TV_LIBRARY_PATH EXT_PATH("infrared/assets/tv.ir")

struct RemoteIrLibrary {
    FlipperFormat* file;
    FuriString* value;
    size_t* offsets;
    size_t count;
};

static bool remote_ir_raw_valid(const uint32_t* timings, size_t count) {
    if(count < 2 || count > REMOTE_IR_MAX_TIMINGS) return false;
    uint32_t total = 0;
    for(size_t i = 0; i < count; i++) {
        if(!timings[i] || timings[i] > 800000 - total) return false;
        total += timings[i];
    }
    return true;
}

bool remote_ir_capture(RemoteIrSignal* signal, const InfraredWorkerSignal* received) {
    if(infrared_worker_signal_is_decoded(received)) {
        const InfraredMessage* message = infrared_worker_get_decoded_signal(received);
        if(message->repeat || !infrared_is_protocol_valid(message->protocol)) return false;
        signal->message = *message;
        signal->count = 0;
        return true;
    }

    const uint32_t* timings;
    size_t count;
    infrared_worker_get_raw_signal(received, &timings, &count);
    if(!remote_ir_raw_valid(timings, count)) return false;
    memcpy(signal->timings, timings, count * sizeof(uint32_t));
    signal->count = count;
    signal->frequency = REMOTE_IR_FREQUENCY;
    signal->duty_cycle = REMOTE_IR_DUTY_CYCLE;
    return true;
}

static bool remote_ir_read_raw(FlipperFormat* file, const char* key, RemoteIrSignal* signal) {
    uint32_t count;
    if(!flipper_format_get_value_count(file, key, &count) || count < 2 ||
       count > REMOTE_IR_MAX_TIMINGS ||
       !flipper_format_read_uint32(file, key, signal->timings, count) ||
       !remote_ir_raw_valid(signal->timings, count) ||
       signal->frequency < 10000 || signal->frequency > 100000 ||
       !(signal->duty_cycle > 0.0f && signal->duty_cycle < 1.0f)) {
        return false;
    }
    signal->count = count;
    return true;
}

static bool remote_ir_read_signal(
    FlipperFormat* file,
    FuriString* value,
    uint32_t version,
    RemoteIrSignal* signal) {
    bool ok = flipper_format_read_string(file, "Type", value);
    if(ok && furi_string_equal_str(value, "Raw")) {
        signal->frequency = REMOTE_IR_FREQUENCY;
        signal->duty_cycle = REMOTE_IR_DUTY_CYCLE;
        if(version >= 2) {
            ok = flipper_format_read_uint32(file, "Frequency", &signal->frequency, 1) &&
                 flipper_format_read_float(file, "Duty_cycle", &signal->duty_cycle, 1);
        }
        ok = ok && remote_ir_read_raw(file, "Data", signal);
    } else if(ok && furi_string_equal_str(value, "Decoded")) {
        signal->count = 0;
        signal->message.repeat = false;
        ok = flipper_format_read_string(file, "Protocol", value);
        if(ok) {
            signal->message.protocol = infrared_get_protocol_by_name(furi_string_get_cstr(value));
            ok = infrared_is_protocol_valid(signal->message.protocol) &&
                 flipper_format_read_uint32(file, "Address", &signal->message.address, 1) &&
                 flipper_format_read_uint32(file, "Command", &signal->message.command, 1);
        }
    } else {
        ok = false;
    }
    return ok;
}

static bool remote_ir_read(Storage* storage, const char* path, const char* key, RemoteIrSignal* signal) {
    FlipperFormat* file = flipper_format_buffered_file_alloc(storage);
    FuriString* value = furi_string_alloc();
    uint32_t version;
    bool ok = flipper_format_buffered_file_open_existing(file, path) &&
              flipper_format_read_header(file, value, &version);
    if(ok && key) {
        ok = furi_string_equal_str(value, TV_CONFIG_FORMAT) && version == REMOTE_IR_VERSION;
        if(ok) {
            while((ok = flipper_format_read_string(file, "Key", value))) {
                if(furi_string_equal_str(value, key)) break;
            }
            flipper_format_set_strict_mode(file, true);
        }
    } else if(ok) {
        ok = furi_string_equal_str(value, REMOTE_IR_FORMAT) &&
             (version == 1 || version == REMOTE_IR_VERSION);
    }
    ok = ok && remote_ir_read_signal(file, value, version, signal);
    furi_string_free(value);
    flipper_format_free(file);
    return ok;
}

bool remote_ir_config_load(Storage* storage, const char* path, const char* key, RemoteIrSignal* signal) {
    if(remote_ir_read(storage, path, key, signal)) return true;
    FuriString* backup = furi_string_alloc_printf("%s.bak", path);
    bool ok = remote_ir_read(storage, furi_string_get_cstr(backup), key, signal);
    furi_string_free(backup);
    return ok;
}

bool remote_ir_load(Storage* storage, const char* path, RemoteIrSignal* signal) {
    return remote_ir_config_load(storage, path, NULL, signal);
}

static bool remote_ir_write_signal(FlipperFormat* file, const RemoteIrSignal* signal) {
    if(signal->count) {
        return flipper_format_write_string_cstr(file, "Type", "Raw") &&
               flipper_format_write_uint32(file, "Frequency", &signal->frequency, 1) &&
               flipper_format_write_float(file, "Duty_cycle", &signal->duty_cycle, 1) &&
               flipper_format_write_uint32(file, "Data", signal->timings, signal->count);
    }
    return flipper_format_write_string_cstr(file, "Type", "Decoded") &&
           flipper_format_write_string_cstr(
               file, "Protocol", infrared_get_protocol_name(signal->message.protocol)) &&
           flipper_format_write_uint32(file, "Address", &signal->message.address, 1) &&
           flipper_format_write_uint32(file, "Command", &signal->message.command, 1);
}

bool remote_ir_config_save(
    Storage* storage,
    const char* path,
    const char* const* keys,
    const RemoteIrSignal* const* signals,
    size_t count) {
    FuriString* temp = furi_string_alloc_printf("%s.tmp", path);
    FuriString* backup = furi_string_alloc_printf("%s.bak", path);
    const char* temp_path = furi_string_get_cstr(temp);
    const char* backup_path = furi_string_get_cstr(backup);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    bool ok = flipper_format_file_open_always(file, temp_path) &&
              flipper_format_write_header_cstr(file, TV_CONFIG_FORMAT, REMOTE_IR_VERSION);
    for(size_t i = 0; ok && i < count; i++) {
        ok = flipper_format_write_string_cstr(file, "Key", keys[i]) &&
             remote_ir_write_signal(file, signals[i]);
    }
    ok = flipper_format_file_close(file) && ok;
    flipper_format_free(file);

    if(ok && storage_file_exists(storage, path)) {
        storage_common_remove(storage, backup_path);
        ok = storage_common_rename(storage, path, backup_path) == FSE_OK;
    }
    if(ok) ok = storage_common_rename(storage, temp_path, path) == FSE_OK;
    if(ok) {
        storage_common_remove(storage, backup_path);
    } else {
        storage_common_remove(storage, temp_path);
        if(!storage_file_exists(storage, path) && storage_file_exists(storage, backup_path)) {
            storage_common_rename(storage, backup_path, path);
        }
    }
    furi_string_free(backup);
    furi_string_free(temp);
    return ok;
}

void remote_ir_send(const RemoteIrSignal* signal) {
    if(signal->count) {
        infrared_send_raw_ext(
            signal->timings, signal->count, true, signal->frequency, signal->duty_cycle);
    } else {
        infrared_send(&signal->message, 1);
    }
}

RemoteIrLibrary* remote_ir_library_open(Storage* storage, const char* key) {
    RemoteIrLibrary* library = calloc(1, sizeof(RemoteIrLibrary));
    library->file = flipper_format_buffered_file_alloc(storage);
    library->value = furi_string_alloc();
    uint32_t version;
    if(!flipper_format_buffered_file_open_existing(library->file, TV_LIBRARY_PATH) ||
       !flipper_format_read_header(library->file, library->value, &version) ||
       !furi_string_equal_str(library->value, "IR library file") || version != 1) {
        remote_ir_library_close(library);
        return NULL;
    }

    FuriString* name = furi_string_alloc_printf("name: %s", key);
    Stream* stream = flipper_format_get_raw_stream(library->file);
    size_t capacity = 0;
    while(stream_read_line(stream, library->value)) {
        furi_string_trim(library->value, "\r\n");
        if(!furi_string_equal(library->value, name)) continue;
        if(library->count == capacity) {
            capacity += 64;
            size_t* offsets = realloc(library->offsets, capacity * sizeof(size_t));
            if(!offsets) {
                furi_string_free(name);
                remote_ir_library_close(library);
                return NULL;
            }
            library->offsets = offsets;
        }
        library->offsets[library->count++] = stream_tell(stream);
    }
    furi_string_free(name);
    flipper_format_set_strict_mode(library->file, true);
    return library;
}

void remote_ir_library_close(RemoteIrLibrary* library) {
    flipper_format_free(library->file);
    furi_string_free(library->value);
    free(library->offsets);
    free(library);
}

size_t remote_ir_library_count(const RemoteIrLibrary* library) {
    return library->count;
}

bool remote_ir_library_read(RemoteIrLibrary* library, size_t index, RemoteIrSignal* signal) {
    if(index >= library->count) return false;
    FlipperFormat* file = library->file;
    Stream* stream = flipper_format_get_raw_stream(file);
    FuriString* value = library->value;
    if(!stream_seek(stream, library->offsets[index], StreamOffsetFromStart) ||
       !flipper_format_read_string(file, "type", value)) {
        return false;
    }
    if(furi_string_equal_str(value, "raw")) {
        return flipper_format_read_uint32(file, "frequency", &signal->frequency, 1) &&
               flipper_format_read_float(file, "duty_cycle", &signal->duty_cycle, 1) &&
               remote_ir_read_raw(file, "data", signal);
    }
    if(!furi_string_equal_str(value, "parsed") ||
       !flipper_format_read_string(file, "protocol", value)) {
        return false;
    }
    signal->message.protocol = infrared_get_protocol_by_name(furi_string_get_cstr(value));
    uint8_t address[4];
    uint8_t command[4];
    if(!infrared_is_protocol_valid(signal->message.protocol) ||
       !flipper_format_read_hex(file, "address", address, sizeof(address)) ||
       !flipper_format_read_hex(file, "command", command, sizeof(command))) {
        return false;
    }
    signal->message.address = 0;
    signal->message.command = 0;
    for(size_t i = 0; i < sizeof(address); i++) {
        signal->message.address |= (uint32_t)address[i] << (8 * i);
        signal->message.command |= (uint32_t)command[i] << (8 * i);
    }
    signal->message.repeat = false;
    signal->count = 0;
    return true;
}
