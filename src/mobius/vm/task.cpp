// A host task is a sequence of independent dispatches. A checkpoint owns
// no VM objects. Restore resolves named functions against a freshly loaded
// program and derives frame bases and result counts from its call sites.
#include "vm/vm.h"
#include "data/function.h"
#include "internal/string_intern.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>

struct MobiusCheckpoint {
    std::vector<unsigned char> bytes;
    std::vector<std::pair<std::string, int>> frames;
    std::string locals;
};

namespace {
using Bytes = std::vector<unsigned char>;
constexpr size_t max_bytes = 1024 * 1024;
constexpr size_t max_frames = 256;

void require(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why);
}

// Detect accidental damage. Checkpoints are trusted host data, never
// executable input accepted from a guest or network peer.
uint32_t checksum(const unsigned char* p, size_t n) {
    uint32_t h = 2166136261u;
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

struct Writer {
    Bytes& b;
    void word(uint32_t v) {
        require(b.size() <= max_bytes - 4, "Checkpoint too large");
        for (int i = 0; i < 4; ++i)
            b.push_back((unsigned char)(v >> (8 * i)));
    }
    void text(const char* s, size_t n) {
        require(n <= max_bytes && b.size() + n + 4 <= max_bytes, "Checkpoint too large");
        word((uint32_t)n);
        b.insert(b.end(), s, s + n);
    }
    void text(const std::string& s) { text(s.data(), s.size()); }
};

struct Reader {
    const unsigned char* p;
    size_t left;
    uint32_t word() {
        require(left >= 4, "Truncated checkpoint");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= uint32_t(*p++) << (8 * i);
        left -= 4;
        return v;
    }
    std::string text() {
        size_t n = word();
        require(n <= left, "Truncated checkpoint string");
        std::string s((const char*)p, n);
        p += n;
        left -= n;
        return s;
    }
};

Value global(MobiusState* state, const std::string& name) {
    int slot = state->findGlobalSlot(name.c_str());
    require(slot >= 0, "No global named " + name);
    return state->getGlobalValue(slot);
}

Prototype* function(MobiusState* state, const std::string& name) {
    Value v = global(state, name);
    require(v.type == VAL_FUNCTION && v.as.function && v.as.function->proto,
            "Task needs a named script function: " + name);
    Prototype* f = v.as.function->proto;
    require(f->name == name && f->upvalues.empty(),
            "Cannot checkpoint a closure or aliased frame: " + name);
    return f;
}

// Only compiler-created, immutable, hoisted globals may be rebound.
std::string hoisted(const std::string& name) {
    if (name.compare(0, 9, "(hoisted:") == 0 && name.back() == ')')
        return name.substr(9, name.size() - 10);
    return {};
}

void show_value(const Value& v, const std::string& name, std::string& view) {
    if (name.empty() || name.front() == '(' || view.size() >= 4096)
        return;
    if (!view.empty())
        view += ", ";
    view += name + "=";
    switch (v.type) {
    case VAL_NIL:
        view += "nil";
        break;
    case VAL_STRING: {
        auto* s = v.as.string;
        view += "\"" + std::string(s->data, std::min<size_t>(64, s->length)) + "\"";
        break;
    }
    case VAL_BOOL:
        view += v.as.boolean ? "true" : "false";
        break;
    case VAL_CHAR:
        view += v.as.character;
        break;
    case VAL_FLOAT64:
        view += std::to_string(v.as.double_val);
        break;
    case VAL_INT64:
        view += std::to_string(v.as.i64);
        break;
    case VAL_UINT64:
        view += std::to_string(v.as.u64);
        break;
    default:
        view += "<";
        view += value_type_name(v.type);
        view += ">";
        break;
    }
}

void save_value(Writer& w, const Value& v, const std::string& name, std::string& view) {
    if (!hoisted(name).empty())
        return;
    show_value(v, name, view);
    w.word((uint32_t)v.type);
    switch (v.type) {
    case VAL_NIL:
        return;
    case VAL_STRING:
        w.text(v.as.string->data, v.as.string->length);
        return;
    case VAL_BOOL:
        w.word(v.as.boolean ? 1 : 0);
        return;
    case VAL_CHAR:
        w.word((unsigned char)v.as.character);
        return;
    case VAL_FLOAT64:
    case VAL_INT64:
    case VAL_UINT64:
        break;
    default:
        throw std::runtime_error("Cannot checkpoint non-scalar local " + name);
    }
    uint64_t bits;
    memcpy(&bits, &v.as, sizeof(bits));
    w.word((uint32_t)bits);
    w.word((uint32_t)(bits >> 32));
}

Value load_value(Reader& r, MobiusState* state, const std::string& name) {
    std::string binding = hoisted(name);
    if (!binding.empty())
        return global(state, binding);
    auto type = r.word();
    switch (type) {
    case VAL_NIL:
        return Value();
    case VAL_STRING: {
        std::string s = r.text();
        return make_heap_string_value(s.data(), s.size());
    }
    case VAL_BOOL:
        return make_bool_value(r.word() != 0);
    case VAL_CHAR:
        return make_char_value((char)r.word());
    case VAL_INT64:
    case VAL_UINT64:
    case VAL_FLOAT64:
        break;
    default:
        throw std::runtime_error("Invalid checkpoint value");
    }
    uint64_t bits = r.word();
    bits |= uint64_t(r.word()) << 32;
    if (type == VAL_UINT64)
        return make_uint64_value(bits);
    if (type == VAL_INT64) {
        int64_t i;
        memcpy(&i, &bits, sizeof(i));
        return make_int64_value(i);
    }
    double d;
    memcpy(&d, &bits, sizeof(d));
    return make_float_value(d);
}

struct Site {
    const std::vector<std::string>& names;
    int count;
    int results;
};

// task_locals contains only compiler-emitted return PCs. Even fused calls
// end in a CALL word, whose A is the register below the callee's base.
Site site(Prototype* p, uint32_t pc, bool leaf) {
    auto it = p->task_locals.find((int)pc);
    require(pc && pc < p->code.size() && it != p->task_locals.end(),
            "Unknown task suspension site in " + p->name);
    auto word = p->code[pc - 1];
    auto op = DECODE_OP(word);
    require(leaf ? op == OP_YIELD : op == OP_CALL || op == OP_CALL_PLAIN,
            "Wrong task suspension site");
    int count = leaf ? (int)it->second.size() : (int)DECODE_A(word);
    require(count <= p->num_registers, "Invalid checkpoint registers");
    return {it->second, count, (int)DECODE_C(word)};
}

std::string local(const Site& s, int i) { return (size_t)i < s.names.size() ? s.names[i] : ""; }

uint32_t layout(Prototype* p) {
    return checksum((const unsigned char*)p->code.data(), p->code.size() * sizeof(uint32_t));
}

void save(MobiusVM& vm, const char* entry, const char* revision, MobiusCheckpoint& cp) {
    require(vm.try_stack_.empty(), "Cannot checkpoint an open try block");
    Writer w{cp.bytes};
    w.text("Mobius-task-1");
    w.text(entry);
    w.text(revision);
    require(vm.call_depth_ <= max_frames, "Too many task frames");
    w.word((uint32_t)vm.call_depth_);
    for (size_t i = 1; i <= vm.call_depth_; ++i) {
        auto& frame = vm.call_stack_[i];
        auto* p = frame.proto;
        require(!frame.upvalue_count && function(vm.state_, p->name) == p,
                "Cannot checkpoint captured locals in " + p->name);
        uint32_t pc = (uint32_t)(frame.ip - p->code.data());
        auto s = site(p, pc, i == vm.call_depth_);
        if (i < vm.call_depth_)
            require(vm.call_stack_[i + 1].base == frame.base + s.count + 1,
                    "Unsupported call frame");
        cp.frames.emplace_back(p->name, p->line_info.at(pc - 1));
        w.text(p->name);
        w.word(layout(p));
        w.word(pc);
        for (int k = 0; k < s.count; ++k) {
            w.word((uint32_t)(vm.type_tags_[frame.base + k] + 1));
            save_value(w, vm.registers_[frame.base + k], local(s, k), cp.locals);
        }
    }
    w.word(checksum(cp.bytes.data(), cp.bytes.size()));
}

void restore(MobiusVM& vm, const std::string& entry, const std::string& revision,
             const unsigned char* data, size_t size) {
    require(data && size >= 4 && size <= max_bytes, "Invalid checkpoint size");
    Reader tail{data + size - 4, 4};
    require(tail.word() == checksum(data, size - 4), "Checkpoint checksum mismatch");
    Reader r{data, size - 4};
    require(r.text() == "Mobius-task-1" && r.text() == entry && r.text() == revision,
            "Checkpoint version, entry or revision mismatch");
    uint32_t depth = r.word();
    require(depth && depth <= max_frames && depth <= vm.max_call_depth_,
            "Invalid checkpoint depth");
    int base = 1, results = 1;
    for (uint32_t i = 0; i < depth; ++i) {
        auto name = r.text();
        auto* p = function(vm.state_, name);
        require(layout(p) == r.word(), "Checkpoint code changed: " + name);
        uint32_t pc = r.word();
        auto s = site(p, pc, i + 1 == depth);
        require(vm.ensureRegisters(base + p->num_registers + 16), "Register stack limit exceeded");
        auto& frame = vm.callStackPush(p, base, results);
        frame.ip = p->code.data() + pc;
        for (int k = 0; k < s.count; ++k) {
            auto tag = r.word();
            require(tag <= VALUE_TYPE_COUNT, "Invalid checkpoint type");
            vm.type_tags_[base + k] = (ValueType)((int)tag - 1);
            vm.registers_[base + k] = load_value(r, vm.state_, local(s, k));
        }
        base += s.count + 1;
        results = s.results;
    }
    require(!r.left, "Trailing checkpoint data");
}

struct Bind {
    MobiusVM* old = MobiusVM::current();
    explicit Bind(MobiusVM* vm) { MobiusVM::setCurrent(vm); }
    ~Bind() { MobiusVM::setCurrent(old); }
};

int fail(MobiusState* state, const char* why) {
    return state->setError(MOBIUS_ERROR_RUNTIME, why, nullptr, 0, 0, nullptr);
}
} // namespace

struct MobiusTask {
    MobiusVM vm;
    std::string view;
    std::string entry, revision;
    enum { Ready, Running, Suspended, Finished } status = Ready;

    MobiusTask(MobiusState* state, const char* name, const char* id)
        : vm(state), entry(name), revision(id) {
        vm.host_task_ = true;
    }
    ~MobiusTask() { vm.popFramesTo(0); }
};

int mobius_task_new(MobiusState* state, const char* entry, const char* revision,
                    const unsigned char* data, size_t size, MobiusTask** out) {
    if (out)
        *out = nullptr;
    if (!state || !out || !entry || !*entry || !revision || !*revision ||
        ((data == nullptr) != (size == 0)))
        return MOBIUS_ERROR_ARGUMENT;
    if (MobiusVM::current())
        return fail(state, "Cannot create a task inside a VM call");
    try {
        auto task = std::make_unique<MobiusTask>(state, entry, revision);
        auto& vm = task->vm;
        auto* p = function(state, entry);
        require(!p->num_params, "Task entry must take no arguments");
        if (size) {
            restore(vm, entry, revision, data, size);
            task->status = MobiusTask::Suspended;
        } else {
            require(vm.ensureRegisters(p->num_registers + 17), "Register stack limit exceeded");
            vm.callStackPush(p, 1, 1).ip = p->code.data();
        }
        *out = task.release();
        return MOBIUS_OK;
    } catch (const std::exception& e) {
        return fail(state, e.what());
    }
}

int mobius_task_resume(MobiusTask* task, MobiusTaskStep* step) {
    if (!task || !step)
        return MOBIUS_ERROR_ARGUMENT;
    auto& vm = task->vm;
    if (MobiusVM::current() || task->status == MobiusTask::Finished)
        return fail(vm.state_, "Cannot resume a running or finished task");
    Bind bind(&vm);
    task->status = MobiusTask::Running;
    vm.armCountHookFromState();
    vm.native_ctx_.registers = vm.registers_.data();
    vm.native_ctx_.capacity = vm.register_capacity_;
    int rc = vm.run(1);
    task->status = rc == 1 ? MobiusTask::Suspended : MobiusTask::Finished;
    if (rc >= 0)
        *step = rc == 1 ? MOBIUS_TASK_YIELDED : MOBIUS_TASK_COMPLETED;
    return rc < 0 ? MOBIUS_ERROR_RUNTIME : MOBIUS_OK;
}

void mobius_task_free(MobiusTask* task) {
    if (task && task->status != MobiusTask::Running)
        delete task;
}

const char* mobius_task_frame(const MobiusTask* task, size_t index, int* line) {
    if (!task || task->status != MobiusTask::Suspended || index >= task->vm.call_depth_)
        return nullptr;
    const auto& frame = task->vm.call_stack_[task->vm.call_depth_ - index];
    const auto* p = frame.proto;
    auto pc = frame.ip - p->code.data();
    if (line)
        *line = pc > 0 && (size_t)pc <= p->line_info.size() ? p->line_info[pc - 1] : 0;
    return p->name.c_str();
}

const char* mobius_task_locals(MobiusTask* task) {
    if (!task || task->status != MobiusTask::Suspended)
        return nullptr;
    auto& vm = task->vm;
    task->view.clear();
    for (size_t i = 1; i <= vm.call_depth_ && task->view.size() < 4096; ++i) {
        const auto& frame = vm.call_stack_[i];
        const auto* p = frame.proto;
        const auto it = p->task_locals.find((int)(frame.ip - p->code.data()));
        if (it == p->task_locals.end())
            continue;
        int count =
            i == vm.call_depth_ ? p->num_registers : vm.call_stack_[i + 1].base - frame.base - 1;
        for (int k = 0; k < count && (size_t)k < it->second.size(); ++k)
            show_value(vm.registers_[frame.base + k], it->second[k], task->view);
    }
    return task->view.c_str();
}

int mobius_task_save(MobiusTask* task, MobiusCheckpoint** out) {
    if (out)
        *out = nullptr;
    if (!task || !out)
        return MOBIUS_ERROR_ARGUMENT;
    if (task->status != MobiusTask::Suspended)
        return fail(task->vm.state_, "Checkpoint requires a suspended task");
    try {
        auto cp = std::make_unique<MobiusCheckpoint>();
        save(task->vm, task->entry.c_str(), task->revision.c_str(), *cp);
        *out = cp.release();
        return MOBIUS_OK;
    } catch (const std::exception& e) {
        return fail(task->vm.state_, e.what());
    }
}

const unsigned char* mobius_checkpoint_data(const MobiusCheckpoint* cp, size_t* size) {
    if (size)
        *size = cp ? cp->bytes.size() : 0;
    return cp ? cp->bytes.data() : nullptr;
}
const char* mobius_checkpoint_frame(const MobiusCheckpoint* cp, size_t index, int* line) {
    if (!cp || index >= cp->frames.size())
        return nullptr;
    auto& f = cp->frames[cp->frames.size() - 1 - index];
    if (line)
        *line = f.second;
    return f.first.c_str();
}
const char* mobius_checkpoint_locals(const MobiusCheckpoint* cp) {
    return cp ? cp->locals.c_str() : nullptr;
}
void mobius_checkpoint_free(MobiusCheckpoint* cp) { delete cp; }

void mobius_enable_checkpoints(MobiusState* state) {
    if (state)
        state->checkpoints = true;
}
