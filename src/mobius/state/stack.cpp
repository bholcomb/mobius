#include <mobius/mobius_plugin.h>
#include "state/stack.h"
#include "state/mobius_state.h"
#include "plugin/module_registry.h"
#include "vm/vm.h"
#include "data/shared_cell.h"
#include "data/enum.h"
#include "data/value.h"
#include "data/table.h"
#include "data/array.h"
#include "data/buffer.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cinttypes>
#include <new>

// ============================================================================
// INTERNAL HELPERS
// ============================================================================

static NativeCallContext* get_nctx(MobiusState* state) {
    if (!state) {
        return nullptr;
    }
    NativeCallContext* nctx = state->nativeContext();
    if (!nctx) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_* called without an available VM context",
                        "Ensure the state has an active VM before calling stack functions",
                        0, 0, nullptr);
        return nullptr;
    }
    return nctx;
}

static int normalize_index(NativeCallContext* nctx, int idx, bool* out_ok) {
    int size = nctx->top - nctx->base;

    if (idx < 0) {
        idx = size + idx;
    }

    if (idx < 0 || idx >= size) {
        *out_ok = false;
        return 0;
    }

    *out_ok = true;
    return nctx->base + idx;
}

// Plugins see a shared value as a snapshot of what it holds: a shallow
// copy taken under its lock. They read it like any array or table, nested
// shared values resolve the same way when read, and reads cannot race with
// fibers changing the original. (Plugins saw an opaque "shared cell" and
// rejected it: json/yaml/toml could not serialize shared data, and shared
// tables could not be passed as options.) A plugin that modifies a shared
// argument in place modifies the snapshot. Core natives use the internal
// stack directly and handle shared values themselves.
static Value shared_snapshot(const Value& cell_value) {
    SharedCell* cell = cell_value.as.shared_cell;
    std::lock_guard<FiberMutex> lock(cell->mutex());
    const Value& inner = cell->unsafeValue();
    if (inner.type == VAL_ARRAY && inner.as.array) {
        ArrayValue* arr = inner.as.array;
        ArrayValue* copy = new (std::nothrow) ArrayValue(gc_heap_of(arr->gcHeader()), arr->length());
        if (!copy) return inner;
        for (size_t i = 0; i < arr->length(); i++) copy->push(arr->get(i));
        return make_array_value(copy);
    }
    if (inner.type == VAL_TABLE && inner.as.table) {
        Table* copy = inner.as.table->copy();
        return copy ? make_table_value(copy) : inner;
    }
    return inner;
}

static Value* get_value_at(MobiusState* state, int idx) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return nullptr;
    bool ok;
    int abs = normalize_index(nctx, idx, &ok);
    if (!ok) {
        int size = nctx->top - nctx->base;
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "Stack index out of bounds (size: %d, idx: %d)", size, idx);
        state->setError(MOBIUS_ERROR_ARGUMENT, buf, nullptr, 0, 0, nullptr);
        return nullptr;
    }
    Value* v = &nctx->registers[abs];
    if (MOBIUS_UNLIKELY(v->type == VAL_SHARED_CELL && v->as.shared_cell)) {
        *v = shared_snapshot(*v);
    }
    return v;
}

static bool check_strict_conversion(MobiusState* state, ValueType from, ValueType to) {
    if (!state) return false;
    if (from == to) return true;

    bool strict = state->config().strict_mode;
    if (state->activeVM()) strict = state->activeVM()->strict_mode_;
    if (strict) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "Type conversion not allowed in strict mode (from %s to %s)",
                 value_type_name(from), value_type_name(to));
        state->setError(MOBIUS_ERROR_TYPE, buf, nullptr, 0, 0, nullptr);
        return false;
    }

    return true;
}

static EnumDefinition* get_enum_definition_at(MobiusState* state, int idx, bool require_definition) {
    Value* val = get_value_at(state, idx);
    if (!val || val->type != VAL_ENUM || !val->as.enum_def) {
        state->setError(MOBIUS_ERROR_ARGUMENT, "Stack value is not an enum",
                        "Pass an enum definition value created by script or mobius_stack_pushNewEnum()",
                        0, 0, nullptr);
        return nullptr;
    }
    if (require_definition && val->aux != -1) {
        state->setError(MOBIUS_ERROR_ARGUMENT, "Stack value is not an enum definition",
                        "Pass the enum definition itself, not an enum member value",
                        0, 0, nullptr);
        return nullptr;
    }
    return val->as.enum_def;
}

// ============================================================================
// PUBLIC C API — all functions below have extern "C" linkage
// ============================================================================

extern "C" {

// ============================================================================
// STACK INSPECTION
// ============================================================================

int mobius_stack_size(MobiusState* state) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return 0;
    return nctx->top - nctx->base;
}

} // extern "C" (temporarily close for internal helper)

static ValueType stack_get_internal_type(MobiusState* state, int idx) {
    if (!state) return VAL_NIL;
    NativeCallContext* nctx = state->nativeContext();
    if (!nctx) return VAL_NIL;

    int size = nctx->top - nctx->base;
    if (idx < 0) idx = size + idx;
    if (idx < 0 || idx >= size) return VAL_NIL;

    // Report a shared value as what it holds, consistent with the snapshot
    // the accessors hand out (get_value_at).
    Value* v = get_value_at(state, idx);
    return v ? v->type : VAL_NIL;
}

static MobiusValueType internal_to_public_type(ValueType t) {
    return (MobiusValueType)t;
}

extern "C" {

MobiusValueType mobius_stack_type(MobiusState* state, int idx) {
    return internal_to_public_type(stack_get_internal_type(state, idx));
}

bool mobius_stack_isNumber(MobiusState* state, int idx) {
    ValueType type = stack_get_internal_type(state, idx);
    return type == VAL_INT64 || type == VAL_FLOAT64;
}

bool mobius_stack_isInteger(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_INT64;
}

bool mobius_stack_isFloat(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_FLOAT64;
}

bool mobius_stack_isString(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_STRING;
}

bool mobius_stack_isBool(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_BOOL;
}

bool mobius_stack_isNil(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_NIL;
}

bool mobius_stack_isTable(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_TABLE;
}

bool mobius_stack_isArray(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_ARRAY;
}

bool mobius_stack_isBuffer(MobiusState* state, int idx) {
    return stack_get_internal_type(state, idx) == VAL_BUFFER;
}

bool mobius_stack_isFunction(MobiusState* state, int idx) {
    ValueType type = stack_get_internal_type(state, idx);
    return type == VAL_FUNCTION || type == VAL_NATIVE_FUNCTION;
}

// ============================================================================
// CONVERSION HELPERS
// ============================================================================

static bool value_to_int64(Value* val, int64_t* out) {
    if (val->type == VAL_SHARED_CELL && val->as.shared_cell) {
        Value inner = val->as.shared_cell->load();
        return value_to_int64(&inner, out);
    }
    switch (val->type) {
        case VAL_INT64:
            *out = val->as.i64;
            return true;
        case VAL_UINT64:
            *out = (int64_t)val->as.u64;
            return true;
        case VAL_FLOAT64:
            *out = (int64_t)val->as.double_val;
            return true;
        case VAL_BOOL:
            *out = val->as.boolean ? 1 : 0;
            return true;
        case VAL_ENUM:
            *out = (int64_t)val->aux;
            return true;
        case VAL_STRING:
            if (val->as.string && val->as.string->data) {
                *out = strtoll(val->as.string->data, NULL, 10);
                return true;
            }
            *out = 0;
            return true;
        default:
            return false;
    }
}

static bool value_to_double(Value* val, double* out) {
    if (val->type == VAL_SHARED_CELL && val->as.shared_cell) {
        Value inner = val->as.shared_cell->load();
        return value_to_double(&inner, out);
    }
    switch (val->type) {
        case VAL_INT64:
            *out = (double)val->as.i64;
            return true;
        case VAL_UINT64:
            *out = (double)val->as.u64;
            return true;
        case VAL_FLOAT64:
            *out = val->as.double_val;
            return true;
        case VAL_ENUM:
            *out = (double)val->aux;
            return true;
        case VAL_STRING:
            if (val->as.string && val->as.string->data) {
                *out = strtod(val->as.string->data, NULL);
                return true;
            }
            *out = 0.0;
            return true;
        default:
            return false;
    }
}

static bool value_to_bool(Value* val) {
    if (val->type == VAL_SHARED_CELL && val->as.shared_cell) {
        Value inner = val->as.shared_cell->load();
        return value_to_bool(&inner);
    }
    switch (val->type) {
        case VAL_NIL:    return false;
        case VAL_BOOL:   return val->as.boolean;
        case VAL_INT64:  return val->as.i64 != 0;
        case VAL_UINT64: return val->as.u64 != 0;
        case VAL_FLOAT64:return val->as.double_val != 0.0;
        case VAL_STRING:
            return val->as.string && val->as.string->data &&
                   val->as.string->data[0] != '\0';
        default:
            return true;
    }
}

static const char* stack_value_to_string(Value* val) {
    static thread_local char buffers[8][256];
    static thread_local size_t next_buffer = 0;
    char* buffer = buffers[next_buffer];
    next_buffer = (next_buffer + 1) % 8;

    if (val->type == VAL_SHARED_CELL && val->as.shared_cell) {
        Value inner = val->as.shared_cell->load();
        return stack_value_to_string(&inner);
    }

    switch (val->type) {
        case VAL_STRING:
            if (val->as.string && val->as.string->data) {
                return val->as.string->data;
            }
            return "";
        case VAL_INT64:
            snprintf(buffer, sizeof(buffers[0]), "%" PRId64, val->as.i64);
            return buffer;
        case VAL_FLOAT64:
            // buffer is a pointer into buffers[], so sizeof(buffer) was 8 and
            // the text was cut to 7 characters.
            format_float(val->as.double_val, buffer, sizeof(buffers[0]));
            return buffer;
        case VAL_BOOL:
            return val->as.boolean ? "true" : "false";
        case VAL_NIL:
            return "nil";
        default:
            snprintf(buffer, sizeof(buffers[0]), "<%s>", value_type_name(val->type));
            return buffer;
    }
}

// ============================================================================
// STACK GETTERS - PERMISSIVE (always convert)
// ============================================================================

int8_t mobius_stack_asInt8(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (int8_t)v;
}

uint8_t mobius_stack_asUInt8(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint8_t)v;
}

int16_t mobius_stack_asInt16(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (int16_t)v;
}

uint16_t mobius_stack_asUInt16(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint16_t)v;
}

int32_t mobius_stack_asInt32(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (int32_t)v;
}

uint32_t mobius_stack_asUInt32(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint32_t)v;
}

int64_t mobius_stack_asInt64(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return v;
}

uint64_t mobius_stack_asUInt64(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint64_t)v;
}

float mobius_stack_asFloat32(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0.0f;
    double v;
    if (!value_to_double(val, &v)) return 0.0f;
    return (float)v;
}

double mobius_stack_asFloat64(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0.0;
    double v;
    if (!value_to_double(val, &v)) return 0.0;
    return v;
}

bool mobius_stack_asBool(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return false;
    return value_to_bool(val);
}

const char* mobius_stack_asString(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return "";
    // Pin heap strings for the duration of the enclosing native call: plugins
    // routinely pop the Value and keep using the returned pointer, which was
    // safe when every string was interned (immortal) but would dangle for a
    // refcounted heap string.
    if (val->type == VAL_STRING) {
        MobiusVM* vm = state->activeVM();
        if (vm) vm->pinForNative(val->as.string);
    }
    return stack_value_to_string(val);
}

const char* mobius_stack_getStringData(MobiusState* state, int idx, size_t* out_length) {
    Value* val = get_value_at(state, idx);
    if (!val) {
        if (out_length) *out_length = 0;
        return "";
    }

    MobiusVM* pin_vm = state->activeVM();   // see mobius_stack_asString

    if (val->type == VAL_SHARED_CELL && val->as.shared_cell) {
        Value inner = val->as.shared_cell->load();
        if (inner.type == VAL_STRING && inner.as.string) {
            if (pin_vm) pin_vm->pinForNative(inner.as.string);
            if (out_length) *out_length = inner.as.string->length;
            return inner.as.string->data;
        }
        if (out_length) *out_length = 0;
        return stack_value_to_string(&inner);
    }

    if (val->type == VAL_STRING && val->as.string) {
        if (pin_vm) pin_vm->pinForNative(val->as.string);
        if (out_length) *out_length = val->as.string->length;
        return val->as.string->data;
    }

    const char* coerced = stack_value_to_string(val);
    if (out_length) *out_length = strlen(coerced);
    return coerced;
}

// ============================================================================
// STACK GETTERS - STRICT (respects strict_types pragma)
// ============================================================================

int8_t mobius_stack_getInt8(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (int8_t)v;
}

uint8_t mobius_stack_getUInt8(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint8_t)v;
}

int16_t mobius_stack_getInt16(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (int16_t)v;
}

uint16_t mobius_stack_getUInt16(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint16_t)v;
}

int32_t mobius_stack_getInt32(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (int32_t)v;
}

uint32_t mobius_stack_getUInt32(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint32_t)v;
}

int64_t mobius_stack_getInt64(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return v;
}

uint64_t mobius_stack_getUInt64(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    if (val->type != VAL_INT64 && !check_strict_conversion(state, val->type, VAL_INT64)) return 0;
    int64_t v;
    if (!value_to_int64(val, &v)) return 0;
    return (uint64_t)v;
}

float mobius_stack_getFloat32(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0.0f;
    if (val->type != VAL_FLOAT64 && !check_strict_conversion(state, val->type, VAL_FLOAT64)) return 0.0f;
    double v;
    if (!value_to_double(val, &v)) return 0.0f;
    return (float)v;
}

double mobius_stack_getFloat64(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0.0;
    if (val->type != VAL_FLOAT64 && !check_strict_conversion(state, val->type, VAL_FLOAT64)) return 0.0;
    double v;
    if (!value_to_double(val, &v)) return 0.0;
    return v;
}

bool mobius_stack_getBool(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return false;
    if (val->type != VAL_BOOL && !check_strict_conversion(state, val->type, VAL_BOOL)) return false;
    return value_to_bool(val);
}

const char* mobius_stack_getString(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return "";
    if (val->type != VAL_STRING && !check_strict_conversion(state, val->type, VAL_STRING)) return "";
    return stack_value_to_string(val);
}

// ============================================================================
// STACK PUSH OPERATIONS
// ============================================================================

static int stack_push(MobiusState* state, Value val) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return MOBIUS_ERROR_RUNTIME;
    if (nctx->top >= nctx->capacity) {
        state->setError(MOBIUS_ERROR_MEMORY,
                        "Native stack overflow",
                        "Reduce the number of values pushed to the stack",
                        0, 0, nullptr);
        return MOBIUS_ERROR_MEMORY;
    }
    nctx->registers[nctx->top++] = val;
    return MOBIUS_OK;
}

void mobius_stack_pushInt8(MobiusState* state, int8_t value) {
    stack_push(state, make_int64_value((int64_t)value));
}

void mobius_stack_pushUInt8(MobiusState* state, uint8_t value) {
    stack_push(state, make_int64_value((int64_t)value));
}

void mobius_stack_pushInt16(MobiusState* state, int16_t value) {
    stack_push(state, make_int64_value((int64_t)value));
}

void mobius_stack_pushUInt16(MobiusState* state, uint16_t value) {
    stack_push(state, make_int64_value((int64_t)value));
}

void mobius_stack_pushInt32(MobiusState* state, int32_t value) {
    stack_push(state, make_int64_value((int64_t)value));
}

void mobius_stack_pushUInt32(MobiusState* state, uint32_t value) {
    stack_push(state, make_int64_value((int64_t)value));
}

void mobius_stack_pushInt64(MobiusState* state, int64_t value) {
    stack_push(state, make_int64_value(value));
}

void mobius_stack_pushUInt64(MobiusState* state, uint64_t value) {
    stack_push(state, make_uint64_value(value));
}

void mobius_stack_pushFloat32(MobiusState* state, float value) {
    stack_push(state, make_float_value((double)value));
}

void mobius_stack_pushFloat64(MobiusState* state, double value) {
    stack_push(state, make_float_value(value));
}

void mobius_stack_pushBool(MobiusState* state, bool value) {
    stack_push(state, make_bool_value(value));
}

void mobius_stack_pushString(MobiusState* state, const char* str) {
    if (!str) {
        stack_push(state, make_nil_value());
        return;
    }
    // Not interned: plugins push runtime data (rows, JSON values, file
    // contents), and the intern pool never frees.
    stack_push(state, make_heap_string_value(str, strlen(str)));
}

void mobius_stack_pushStringLength(MobiusState* state, const char* str, size_t length) {
    if (!str) {
        stack_push(state, make_nil_value());
        return;
    }
    stack_push(state, make_heap_string_value(str, length));   // see pushString
}

void mobius_stack_pushNil(MobiusState* state) {
    stack_push(state, make_nil_value());
}

void mobius_stack_pushNewTable(MobiusState* state, size_t capacity) {
    Table* table = new (std::nothrow) Table(state, capacity == 0 ? 16 : capacity);
    if (!table) {
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to create table",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, make_table_value(table));
}

void mobius_stack_pushNewArray(MobiusState* state, size_t capacity) {
    ArrayValue* array = new (std::nothrow) ArrayValue(state->gcHeap(), capacity == 0 ? 8 : capacity);
    if (!array) {
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to create array",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, make_array_value(array));
}

void mobius_stack_pushNewBuffer(MobiusState* state, size_t size) {
    BufferValue* buffer = new (std::nothrow) BufferValue(size, 0, false, false);
    if (!buffer || !buffer->ok()) {
        if (buffer) buffer->release();
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to create buffer",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, make_buffer_value(buffer));
}

void mobius_stack_pushBufferCopy(MobiusState* state, const void* data, size_t size) {
    BufferValue* buffer = new (std::nothrow) BufferValue(0, 0, false, false);
    if (!buffer || !buffer->ok()) {
        if (buffer) buffer->release();
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to create buffer",
                        nullptr, 0, 0, nullptr);
        return;
    }
    if (size > 0 && (!data || !buffer->appendBytes((const uint8_t*)data, size))) {
        buffer->release();
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to initialize buffer",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, make_buffer_value(buffer));
}

void mobius_stack_pushBufferExternal(MobiusState* state, void* data, size_t size,
                                     MobiusBufferReleaseFn release, void* userdata,
                                     bool readonly) {
    BufferValue* buffer = new (std::nothrow) BufferValue(data, size,
                                                         (BufferValue::ReleaseFn)release,
                                                         userdata, readonly);
    if (!buffer || !buffer->ok()) {
        if (buffer) buffer->release();
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to wrap external buffer",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, make_buffer_value(buffer));
}

void* mobius_stack_getBufferData(MobiusState* state, int idx, size_t* out_size) {
    Value* buffer_val = get_value_at(state, idx);
    if (!buffer_val || buffer_val->type != VAL_BUFFER || !buffer_val->as.buffer) {
        if (out_size) *out_size = 0;
        return nullptr;
    }
    if (out_size) *out_size = buffer_val->as.buffer->size();
    return buffer_val->as.buffer->data();
}

size_t mobius_stack_getBufferSize(MobiusState* state, int idx) {
    Value* buffer_val = get_value_at(state, idx);
    if (!buffer_val || buffer_val->type != VAL_BUFFER || !buffer_val->as.buffer) return 0;
    return buffer_val->as.buffer->size();
}

bool mobius_stack_bufferIsFixed(MobiusState* state, int idx) {
    Value* buffer_val = get_value_at(state, idx);
    return buffer_val && buffer_val->type == VAL_BUFFER && buffer_val->as.buffer &&
           buffer_val->as.buffer->isFixed();
}

bool mobius_stack_bufferIsReadonly(MobiusState* state, int idx) {
    Value* buffer_val = get_value_at(state, idx);
    return buffer_val && buffer_val->type == VAL_BUFFER && buffer_val->as.buffer &&
           buffer_val->as.buffer->isReadonly();
}

// ============================================================================
// VARIABLE OPERATIONS
// These operate on the global/current environment, not the native call stack.
// ============================================================================

void mobius_stack_getVariable(MobiusState* state, const char* name) {
    if (!name) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_getVariable() - NULL variable name",
                        nullptr, 0, 0, nullptr);
        return;
    }

    int slot = state->findGlobalSlot(name);
    Value global = (slot >= 0) ? state->getGlobalValue(slot) : make_nil_value();
    if (slot >= 0 && (global.flags & VAL_FLAG_DEFINED)) {
        stack_push(state, global);
    } else {
        stack_push(state, make_nil_value());
    }
}

void mobius_stack_getGlobal(MobiusState* state, const char* name) {
    if (!name) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_getGlobal() - NULL variable name",
                        nullptr, 0, 0, nullptr);
        return;
    }

    int slot = state->findGlobalSlot(name);
    Value global = (slot >= 0) ? state->getGlobalValue(slot) : make_nil_value();
    if (slot >= 0 && (global.flags & VAL_FLAG_DEFINED)) {
        stack_push(state, global);
    } else {
        stack_push(state, make_nil_value());
    }
}

void mobius_stack_setVariable(MobiusState* state, const char* name) {
    if (!name) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_setVariable() - NULL variable name",
                        nullptr, 0, 0, nullptr);
        return;
    }

    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_setVariable() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value val = nctx->registers[--nctx->top];
    int slot = state->assignGlobalSlot(name);
    if (slot < 0) return;
    state->setGlobalValue(slot, val);
}

void mobius_stack_setGlobal(MobiusState* state, const char* name) {
    if (!name) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_setGlobal() - NULL variable name",
                        nullptr, 0, 0, nullptr);
        return;
    }

    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_setGlobal() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value val = nctx->registers[--nctx->top];
    int slot = state->assignGlobalSlot(name);
    if (slot < 0) return;
    state->setGlobalValue(slot, val);
}

// ============================================================================
// TABLE OPERATIONS
// ============================================================================

void mobius_stack_setTableField(MobiusState* state, int table_idx, const char* key) {
    if (!key) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_setTableField() - NULL key",
                        nullptr, 0, 0, nullptr);
        return;
    }

    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_setTableField() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value* table_val = get_value_at(state, table_idx);
    if (!table_val) return;
    if (table_val->type != VAL_TABLE) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_setTableField() - Expected table",
                        nullptr, 0, 0, nullptr);
        return;
    }
    if (table_val->as.table->isFrozen()) {
        state->setError(MOBIUS_ERROR_TYPE, "mobius_stack_setTableField() - cannot modify a const table",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value key_val   = make_heap_string_value(key, strlen(key));   // keys can be data too
    Value field_val = nctx->registers[--nctx->top];
    table_val->as.table->set(key_val, field_val);
}

void mobius_stack_getTableField(MobiusState* state, int table_idx, const char* key) {
    if (!key) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_getTableField() - NULL key",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value* table_val = get_value_at(state, table_idx);
    if (!table_val) return;
    if (table_val->type != VAL_TABLE) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_getTableField() - Expected table",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value key_val = make_heap_string_value(key, strlen(key));   // a lookup: don't intern
    stack_push(state, table_val->as.table->get(key_val));
}

size_t mobius_stack_getTableSize(MobiusState* state, int table_idx) {
    Value* table_val = get_value_at(state, table_idx);
    if (!table_val || table_val->type != VAL_TABLE) return 0;
    return table_val->as.table->size();
}

void mobius_stack_getTableKeys(MobiusState* state, int table_idx) {
    Value* table_val = get_value_at(state, table_idx);
    if (!table_val) return;
    if (table_val->type != VAL_TABLE) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_getTableKeys() - Expected table",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Table* tbl = table_val->as.table;
    mobius_stack_pushNewArray(state, tbl->size());
    int arr_idx = mobius_stack_size(state) - 1;

    tbl->forEach([&](const Value& key, const Value& /*value*/) {
        stack_push(state, key);
        mobius_stack_arrayPush(state, arr_idx);
    });
}

// ============================================================================
// ARRAY OPERATIONS
// ============================================================================

void mobius_stack_setArrayElement(MobiusState* state, int array_idx, size_t element_idx) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_setArrayElement() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value* array_val = get_value_at(state, array_idx);
    if (!array_val) return;
    if (array_val->type != VAL_ARRAY) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_setArrayElement() - Expected array",
                        nullptr, 0, 0, nullptr);
        return;
    }
    if (array_val->as.array->isFrozen()) {
        state->setError(MOBIUS_ERROR_TYPE, "mobius_stack_setArrayElement() - cannot modify a const array",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value element_val = nctx->registers[--nctx->top];
    array_val->as.array->set(element_idx, element_val);
}

void mobius_stack_getArrayElement(MobiusState* state, int array_idx, size_t element_idx) {
    Value* array_val = get_value_at(state, array_idx);
    if (!array_val) return;
    if (array_val->type != VAL_ARRAY) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_getArrayElement() - Expected array",
                        nullptr, 0, 0, nullptr);
        return;
    }

    stack_push(state, array_val->as.array->get(element_idx));
}

size_t mobius_stack_getArrayLength(MobiusState* state, int array_idx) {
    Value* array_val = get_value_at(state, array_idx);
    if (!array_val || array_val->type != VAL_ARRAY) return 0;
    return array_val->as.array->length();
}

void mobius_stack_arrayPush(MobiusState* state, int array_idx) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_arrayPush() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value* array_val = get_value_at(state, array_idx);
    if (!array_val) return;
    if (array_val->type != VAL_ARRAY) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_arrayPush() - Expected array",
                        nullptr, 0, 0, nullptr);
        return;
    }
    if (array_val->as.array->isFrozen()) {
        state->setError(MOBIUS_ERROR_TYPE, "mobius_stack_arrayPush() - cannot modify a const array",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value element_val = nctx->registers[--nctx->top];
    array_val->as.array->push(element_val);
}

void mobius_stack_arrayPop(MobiusState* state, int array_idx) {
    Value* array_val = get_value_at(state, array_idx);
    if (!array_val) return;
    if (array_val->type != VAL_ARRAY) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_arrayPop() - Expected array",
                        nullptr, 0, 0, nullptr);
        return;
    }

    if (array_val->as.array->isFrozen()) {
        state->setError(MOBIUS_ERROR_TYPE, "mobius_stack_arrayPop() - cannot modify a const array",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, array_val->as.array->pop());
}

void mobius_stack_arrayInsert(MobiusState* state, int array_idx, size_t element_idx) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_arrayInsert() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value* array_val = get_value_at(state, array_idx);
    if (!array_val) return;
    if (array_val->type != VAL_ARRAY) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_arrayInsert() - Expected array",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value element_val = nctx->registers[--nctx->top];
    if (array_val->as.array->isFrozen()) {
        state->setError(MOBIUS_ERROR_TYPE, "mobius_stack_arrayInsert() - cannot modify a const array",
                        nullptr, 0, 0, nullptr);
        return;
    }
    array_val->as.array->insert(element_idx, element_val);
}

void mobius_stack_arrayRemove(MobiusState* state, int array_idx, size_t element_idx) {
    Value* array_val = get_value_at(state, array_idx);
    if (!array_val) return;
    if (array_val->type != VAL_ARRAY) {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_stack_arrayRemove() - Expected array",
                        nullptr, 0, 0, nullptr);
        return;
    }

    if (array_val->as.array->isFrozen()) {
        state->setError(MOBIUS_ERROR_TYPE, "mobius_stack_arrayRemove() - cannot modify a const array",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, array_val->as.array->remove(element_idx));
}

// ============================================================================
// STACK MANIPULATION
// ============================================================================

void mobius_stack_pop(MobiusState* state, int count) {
    if (count < 0) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_stack_pop() - Invalid negative count",
                        nullptr, 0, 0, nullptr);
        return;
    }

    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    int size = nctx->top - nctx->base;
    if (count > size) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_stack_pop() - Cannot pop more values than stack size",
                        nullptr, 0, 0, nullptr);
        return;
    }

    nctx->top -= count;
}

void mobius_stack_copy(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return;
    Value copy = *val;
    stack_push(state, copy);
}

// ============================================================================
// TYPE METATABLE OPERATIONS
// ============================================================================

static ValueType public_to_internal_type(MobiusValueType t) {
    return (ValueType)t;
}

void mobius_push_type_metatable(MobiusState* state, MobiusValueType type) {
    ValueType vt = public_to_internal_type(type);
    Table* mt = state->typeMetatable(vt);
    if (mt) {
        stack_push(state, make_table_value(mt->retain()));
    } else {
        stack_push(state, make_nil_value());
    }
}

void mobius_set_type_metatable(MobiusState* state, MobiusValueType type) {
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_set_type_metatable() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value val = nctx->registers[--nctx->top];
    ValueType vt = public_to_internal_type(type);

    if (val.type == VAL_TABLE) {
        state->setTypeMetatable(vt, val.as.table);
    } else if (val.type == VAL_NIL) {
        state->setTypeMetatable(vt, nullptr);
    } else {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_set_type_metatable() - Expected table or nil",
                        nullptr, 0, 0, nullptr);
    }
}

void mobius_push_userdata_type_metatable(MobiusState* state, const char* type_name) {
    if (!state || !type_name) {
        if (state) stack_push(state, make_nil_value());
        return;
    }
    MobiusString* type_tag = state->stringPool()->intern(type_name);
    Table* mt = state->userdataTypeMetatable(type_tag);
    if (mt) {
        stack_push(state, make_table_value(mt->retain()));
    } else {
        stack_push(state, make_nil_value());
    }
}

void mobius_set_userdata_type_metatable(MobiusState* state, const char* type_name) {
    if (!state || !type_name) return;
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx) return;
    if (nctx->top <= nctx->base) {
        state->setError(MOBIUS_ERROR_RUNTIME,
                        "mobius_set_userdata_type_metatable() - Stack is empty",
                        nullptr, 0, 0, nullptr);
        return;
    }

    Value val = nctx->registers[--nctx->top];
    MobiusString* type_tag = state->stringPool()->intern(type_name);
    if (val.type == VAL_TABLE) {
        state->setUserdataTypeMetatable(type_tag, val.as.table);
    } else if (val.type == VAL_NIL) {
        state->setUserdataTypeMetatable(type_tag, nullptr);
    } else {
        state->setError(MOBIUS_ERROR_TYPE,
                        "mobius_set_userdata_type_metatable() - Expected table or nil",
                        nullptr, 0, 0, nullptr);
    }
}

// ============================================================================
// PUBLIC API — Native function registration
// ============================================================================

// A host function value: the id of (func, userdata) in the value's aux
// field. Unlike a built-in native, it never moves to another thread while
// it runs.
static Value host_function_value(MobiusState* state, MobiusCFunction func, void* userdata) {
    Value fval = make_native_function_value(func);
    fval.aux = state->hostFunctionId(func, userdata);
    return fval;
}

void mobius_stack_pushFunction(MobiusState* state, MobiusCFunction func, void* userdata) {
    if (!state || !func) return;
    stack_push(state, host_function_value(state, func, userdata));
}

void mobius_register_function(MobiusState* state, const char* name,
                              MobiusCFunction func, void* userdata) {
    if (!state || !name || !func) return;
    Value fval = host_function_value(state, func, userdata);
    // Read-only like the built-in functions: scripts can't reassign it, and
    // spawned fibers may call it (they can't use writable top-level globals).
    // Registering the name again replaces it.
    fval.flags |= VAL_FLAG_READONLY;
    int slot = state->assignGlobalSlot(name);
    if (slot < 0) return;
    state->setGlobalValue(slot, fval);
}

int mobius_register_module(MobiusState* state, const char* name) {
    if (!state || !name || !state->registry()) return MOBIUS_ERROR_ARGUMENT;
    NativeCallContext* nctx = get_nctx(state);
    if (!nctx || nctx->top <= nctx->base) return MOBIUS_ERROR_ARGUMENT;
    Value val = nctx->registers[--nctx->top];
    if (val.type != VAL_TABLE || !val.as.table) return MOBIUS_ERROR_TYPE;
    // The registry keeps its own reference: the popped slot's reference
    // goes with the next push over it. (It is rooted there too: the GC
    // visits registered module tables.)
    state->registry()->registerBuiltinModule(name, val.as.table->retain());
    return MOBIUS_OK;
}

// ============================================================================
// PUBLIC API — Global variable control (sandboxing)
// ============================================================================

void mobius_set_global_readonly(MobiusState* state, const char* name,
                                bool readonly) {
    if (!state || !name) return;
    state->setGlobalReadonly(name, readonly);
}

void mobius_remove_global(MobiusState* state, const char* name) {
    if (!state || !name) return;
    state->removeGlobal(name);
}

// ============================================================================
// PUBLIC API — Protected call (call a Mobius function from native code)
// ============================================================================

int mobius_pcall(MobiusState* state, int nargs, int nresults) {
    if (!state) return -1;
    MobiusVM* vm = state->activeVM();
    NativeCallContext* nctx = state->nativeContext();
    if (!vm || !nctx) return -1;

    int func_slot = nctx->top - nargs - 1;
    if (func_slot < nctx->base) return -1;

    Value func_val = nctx->registers[func_slot];

    // Use dynamic allocation only if nargs exceeds inline buffer
    static constexpr int INLINE_ARGS = 16;
    Value inline_args[INLINE_ARGS];
    Value* args = (nargs <= INLINE_ARGS) ? inline_args : new (std::nothrow) Value[nargs];
    if (!args) return -1;

    for (int i = 0; i < nargs; i++) {
        args[i] = nctx->registers[func_slot + 1 + i];
    }

    nctx->top = func_slot;

    int rc;
    if (func_val.type == VAL_NATIVE_FUNCTION) {
        for (int i = 0; i < nargs; i++) {
            nctx->registers[nctx->top++] = args[i];
        }
        if (args != inline_args) delete[] args;
        size_t keepalive_mark = vm->native_keepalive_.size();
        vm->native_depth_++;
        rc = vm->invokeNative(func_val, nargs);
        vm->native_depth_--;
        vm->trimNativeKeepalive(keepalive_mark);
        if (rc < 0) return -1;
        return rc;
    }

    if (func_val.type != VAL_FUNCTION || !func_val.as.function) {
        if (args != inline_args) delete[] args;
        return state->error("pcall: value is not a function");
    }

    MobiusFunction* mf = func_val.as.function;
    // Parameters with defaults may be omitted (see Prototype::min_params).
    int required = (mf->proto && mf->proto->min_params >= 0) ? mf->proto->min_params
                                                             : (int)mf->param_count;
    if (!mf->proto || nargs > (int)mf->param_count || nargs < required) {
        if (args != inline_args) delete[] args;
        return state->error("pcall: argument count mismatch");
    }

    Prototype* child_proto = mf->proto;

    int caller_top = vm->callStackTop().base +
                     vm->callStackTop().proto->num_registers;
    int pcall_base = caller_top;
    int child_base = pcall_base + 1;
    int needed = child_base + child_proto->num_registers + 16;
    if (!vm->ensureRegisters(needed)) {
        if (args != inline_args) delete[] args;
        return -1;
    }

    vm->registers_[pcall_base] = func_val;
    for (int i = 0; i < nargs; i++) {
        vm->registers_[child_base + i] = args[i];
    }
    for (int i = nargs; i < (int)mf->param_count; i++) {
        vm->registers_[child_base + i] = Value();   // omitted: the default applies
    }
    if (args != inline_args) delete[] args;

    nctx->registers = vm->registers_.data();
    nctx->capacity = (int)vm->registers_.size();

    CallInfo& child_ci = vm->callStackPush(child_proto, child_base, nresults + 1);
    child_ci.ip = child_proto->code.data();   // entry push: no caller saved an ip
    if (mf->upvalues && mf->upvalue_count > 0) {
        if (!child_ci.setUpvaluesFrom(mf->upvalues, mf->upvalue_count)) {
            state->setError(MOBIUS_ERROR_MEMORY,
                            "Failed to allocate closure upvalues",
                            nullptr, 0, 0, nullptr);
            return MOBIUS_ERROR_MEMORY;
        }
    }

    int saved_base = vm->native_ctx_.base;
    int saved_top  = vm->native_ctx_.top;

    size_t depth = vm->callStackSize() - 1;
    rc = vm->run(depth);

    nctx->registers = vm->registers_.data();
    nctx->capacity  = (int)vm->registers_.size();
    nctx->base = saved_base;
    nctx->top  = saved_top;

    if (rc < 0) {
        vm->popFramesTo(depth - 1);   // the failed run's frames (see callValue)
        return -1;
    }

    int actual_results = (nresults > 0) ? nresults : 1;
    for (int i = 0; i < actual_results; i++) {
        nctx->registers[nctx->top++] = vm->registers_[pcall_base + i];
    }

    return actual_results;
}

MobiusValueRef mobius_ref_value(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    if (!val) return 0;
    return state->createValueRef(*val);
}

bool mobius_unref_value(MobiusState* state, MobiusValueRef ref) {
    if (!state) return false;
    return state->releaseValueRef(ref);
}

bool mobius_push_ref(MobiusState* state, MobiusValueRef ref) {
    if (!state) return false;
    Value value;
    if (!state->copyValueRef(ref, &value)) return false;
    return stack_push(state, value) == MOBIUS_OK;
}

int mobius_call_ref(MobiusState* state, MobiusValueRef function_ref,
                    const MobiusValueRef* arg_refs, size_t nargs,
                    int nresults) {
    if (!state) return -1;

    Value function;
    if (!state->copyValueRef(function_ref, &function)) {
        state->setError(MOBIUS_ERROR_ARGUMENT,
                        "mobius_call_ref() received an invalid function ref",
                        nullptr, 0, 0, nullptr);
        return -1;
    }

    std::vector<Value> args;
    args.reserve(nargs);
    for (size_t i = 0; i < nargs; i++) {
        Value arg;
        if (!state->copyValueRef(arg_refs[i], &arg)) {
            state->setError(MOBIUS_ERROR_ARGUMENT,
                            "mobius_call_ref() received an invalid argument ref",
                            nullptr, 0, 0, nullptr);
            return -1;
        }
        args.push_back(std::move(arg));
    }

    std::vector<Value> results;
    int rc = state->callValue(function, args.data(), (int)nargs, nresults, &results);
    if (rc < 0) return -1;

    for (const Value& result : results) {
        if (stack_push(state, result) != MOBIUS_OK) return -1;
    }
    return rc;
}

// ============================================================================
// PUBLIC API — Userdata
// ============================================================================

void mobius_stack_pushUserdata(MobiusState* state, void* ptr,
                               void (*destructor)(void*),
                               const char* type_name, size_t size) {
    stack_push(state, make_userdata_value(state, ptr, destructor, type_name, size));
}

void mobius_stack_pushNewEnum(MobiusState* state, const char* name) {
    const char* enum_name = (name && name[0] != '\0') ? name : "Enum";
    EnumDefinition* definition = new (std::nothrow) EnumDefinition(enum_name, NUM_INT64);
    if (!definition) {
        state->setError(MOBIUS_ERROR_MEMORY, "Failed to allocate enum definition",
                        nullptr, 0, 0, nullptr);
        return;
    }
    stack_push(state, Value::makeEnum(definition, -1));
    definition->release();
}

bool mobius_stack_enumAddMember(MobiusState* state, int enum_idx,
                                const char* member_name, int64_t value) {
    if (!member_name || member_name[0] == '\0') {
        state->setError(MOBIUS_ERROR_ARGUMENT, "Enum member name must not be empty",
                        nullptr, 0, 0, nullptr);
        return false;
    }
    EnumDefinition* definition = get_enum_definition_at(state, enum_idx, true);
    if (!definition) return false;
    definition->addMember(member_name, value);
    return true;
}

bool mobius_stack_enumAddAutoMember(MobiusState* state, int enum_idx,
                                    const char* member_name) {
    if (!member_name || member_name[0] == '\0') {
        state->setError(MOBIUS_ERROR_ARGUMENT, "Enum member name must not be empty",
                        nullptr, 0, 0, nullptr);
        return false;
    }
    EnumDefinition* definition = get_enum_definition_at(state, enum_idx, true);
    if (!definition) return false;
    definition->addAutoMember(member_name);
    return true;
}

bool mobius_stack_getEnumMember(MobiusState* state, int enum_idx,
                                const char* member_name) {
    if (!member_name || member_name[0] == '\0') {
        state->setError(MOBIUS_ERROR_ARGUMENT, "Enum member name must not be empty",
                        nullptr, 0, 0, nullptr);
        return false;
    }
    EnumDefinition* definition = get_enum_definition_at(state, enum_idx, false);
    if (!definition) return false;
    const EnumMember* member = definition->findMember(member_name);
    if (!member) return false;
    stack_push(state, Value::makeEnum(definition, member->value));
    return true;
}

bool mobius_stack_getEnumValue(MobiusState* state, int enum_idx, int64_t value) {
    if (value < INT32_MIN || value > INT32_MAX) {
        state->setError(MOBIUS_ERROR_ARGUMENT, "Enum value does not fit in 32 bits",
                        nullptr, 0, 0, nullptr);
        return false;
    }
    EnumDefinition* definition = get_enum_definition_at(state, enum_idx, false);
    if (!definition) return false;
    stack_push(state, Value::makeEnum(definition, value));
    return true;
}

bool mobius_stack_isUserdata(MobiusState* state, int idx) {
    Value* val = get_value_at(state, idx);
    return val && val->type == VAL_USERDATA;
}

void* mobius_stack_getUserdata(MobiusState* state, int idx, const char** out_type_name) {
    Value* val = get_value_at(state, idx);
    if (!val || val->type != VAL_USERDATA || !val->as.userdata) return NULL;
    if (out_type_name) *out_type_name = val->as.userdata->type_name;
    return val->as.userdata->ptr;
}

} // extern "C"
