#include "frontend/diagnostics.h"
#include "vm/compiler.h"
#include "vm/ast_scan.h"

static inline bool type_is_numeric(ValueType t) {
    return t == VAL_INT64 || t == VAL_UINT64 || t == VAL_FLOAT64;
}
#include "state/mobius_state.h"
#include "library/library.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <limits>

// ============================================================================
// Constructor
// ============================================================================

Compiler::Compiler(StringInternPool* pool, MobiusState* state, GlobalEnvironment* globals)
    : current_(nullptr), pool_(pool), state_(state), globals_(globals)
{
    const PluginFunction* reg = get_library_registry();
    if (reg) {
        for (size_t i = 0; reg[i].name != nullptr; i++) {
            native_return_types_[reg[i].name] = (ValueType)reg[i].return_type;
            global_types_[reg[i].name] = VAL_NATIVE_FUNCTION;
        }
    }
}

// ============================================================================
// Public API
// ============================================================================

Prototype* Compiler::compile(Stmt** statements, size_t count,
                             const char* source_name) {

    had_error_ = false;
    unreachable_ = false;
    override_mode_ = state_ ? state_->compileOverrideBehavior() : MOBIUS_OVERRIDE_ERROR;
    FunctionState fs;
    initCompiler(nullptr, source_name);

    top_level_decls_ = TopLevelDecls();
    collect_top_level_decls(statements, count, top_level_decls_);

    compileBlock(statements, count);
    emitReturn(0, 0);

    Prototype* proto = endCompiler();
    if (had_error_) {
        delete proto;
        return nullptr;
    }
    return proto;
}

// ============================================================================
// Compiler state management
// ============================================================================

Compiler::FunctionState* Compiler::initCompiler(FunctionState* enclosing,
                                                const char* name) {
    auto* fs = new FunctionState();
    fs->proto = new Prototype();
    fs->proto->globals = globals_;
    fs->enclosing = enclosing;
    if (name) {
        fs->proto->name = name;
        if (!enclosing) {
            fs->proto->source = name;
        }
    }
    // Nested functions inherit the source filename from the enclosing scope
    if (enclosing && !enclosing->proto->source.empty()) {
        fs->proto->source = enclosing->proto->source;
    }
    fs->scope_depth = 0;
    fs->free_reg = 0;
    fs->max_reg = 0;

    current_ = fs;
    return fs;
}

Prototype* Compiler::endCompiler() {
    Prototype* proto = current_->proto;
    proto->num_registers = current_->max_reg;

    peepholeOptimize(proto);

    FunctionState* fs = current_;
    current_ = fs->enclosing;
    delete fs;
    return proto;
}

// ============================================================================
// Register management
// ============================================================================

int Compiler::allocReg() {
    int reg = current_->free_reg++;
    if (current_->free_reg > current_->max_reg) {
        current_->max_reg = current_->free_reg;
    }
    if (reg > 127) {
        // Registers 128..255 collide with the RK constant encoding (bit 0x80
        // marks a constant-pool reference in B/C operand fields), so a
        // register-heavy function would silently read constants instead of
        // registers. Fail loudly instead.
        compile_diag("Compile error [%s:%d]: function requires more than 128 registers\n",
                current_->proto->source.c_str(), currentLine_);
        had_error_ = true;
        return 127;
    }
    if (reg > 255) {
        compile_diag("Compile error: register overflow (> 255) — function uses too many locals/temporaries\n");
        had_error_ = true;
    }
    return reg;
}

void Compiler::allocRegs(int count) {
    current_->free_reg += count;
    if (current_->free_reg > current_->max_reg) {
        current_->max_reg = current_->free_reg;
    }
    if (current_->free_reg > 256) {
        compile_diag("Compile error: register overflow (> 255) — function uses too many locals/temporaries\n");
        had_error_ = true;
    }
}

void Compiler::freeReg() {
    current_->free_reg--;
}

void Compiler::freeRegs(int count) {
    current_->free_reg -= count;
}

void Compiler::setFreeReg(int reg) {
    current_->free_reg = reg;
}

void Compiler::reserveRegs(int count) {
    allocRegs(count);
}

// ============================================================================
// Scope management
// ============================================================================

void Compiler::beginScope() {
    current_->scope_depth++;
}

void Compiler::endScope() {
    current_->scope_depth--;

    // Pop locals that belong to the scope we're leaving
    while (!current_->locals.empty() &&
           current_->locals.back().depth > current_->scope_depth) {

        if (current_->locals.back().is_captured) {
            int reg = (int)current_->locals.size() - 1;
            emitABC(OP_CLOSE, (uint8_t)reg, 0, 0);
        }
        current_->locals.pop_back();
        freeReg();
    }
}

// ============================================================================
// Local variable management
// ============================================================================

int Compiler::addLocal(const char* name, bool maybe_shared) {
    int reg = allocReg();
    current_->locals.push_back({name, current_->scope_depth, false, VAL_UNKNOWN, maybe_shared});
    return reg;
}

int Compiler::resolveLocal(const char* name) {
    for (int i = (int)current_->locals.size() - 1; i >= 0; i--) {
        if (current_->locals[i].name == name) {
            return i;
        }
    }
    return -1;
}

int Compiler::resolveUpvalue(FunctionState* fs, const char* name) {
    if (!fs->enclosing) return -1;

    // Check enclosing function's locals
    FunctionState* enclosing = fs->enclosing;
    for (int i = (int)enclosing->locals.size() - 1; i >= 0; i--) {
        if (enclosing->locals[i].name == name) {
            enclosing->locals[i].is_captured = true;
            return addUpvalue(fs, (uint8_t)i, true,
                              enclosing->locals[i].inferred_type,
                              enclosing->locals[i].maybe_shared);
        }
    }

    // Check enclosing function's upvalues (recursive)
    int upvalue = resolveUpvalue(enclosing, name);
    if (upvalue != -1) {
        ValueType uv_type = enclosing->proto->upvalues[upvalue].type;
        bool uv_shared = enclosing->proto->upvalues[upvalue].maybe_shared;
        return addUpvalue(fs, (uint8_t)upvalue, false, uv_type, uv_shared);
    }

    return -1;
}

int Compiler::addUpvalue(FunctionState* fs, uint8_t index, bool is_local,
                         ValueType type, bool maybe_shared) {
    auto& upvalues = fs->proto->upvalues;

    // Reuse existing upvalue if already captured
    for (int i = 0; i < (int)upvalues.size(); i++) {
        if (upvalues[i].index == index && upvalues[i].in_stack == is_local) {
            return i;
        }
    }

    upvalues.push_back({index, is_local, type, maybe_shared});
    return (int)upvalues.size() - 1;
}

// ============================================================================
// Constant management
// ============================================================================

int Compiler::stringConstant(const char* name) {
    MobiusString* str = pool_->intern(name);
    return current_->proto->addStringConstant(str);
}

uint8_t Compiler::makeRK(int const_idx) {
    if (const_idx < 0) return 0;
    if (const_idx <= (int)RK_INDEX_MASK) {
        return MAKE_RK((uint8_t)const_idx);
    }
    int reg = allocReg();
    emitLoadK(reg, const_idx);
    return (uint8_t)reg;
}

// ============================================================================
// Code emission wrappers
// ============================================================================

int Compiler::emitABC(OpCode op, uint8_t a, uint8_t b, uint8_t c) {
    int pc = current_->proto->emitABC(op, a, b, c, currentLine_);
    if (state_ && state_->checkpoints && (op == OP_YIELD || op == OP_CALL || op == OP_CALL_PLAIN)) {
        auto& names = current_->proto->task_locals[pc + 1];
        for (const auto& local : current_->locals) names.emplace_back(local.name ? local.name : "");
    }
    return pc;
}

int Compiler::emitABC_D64(OpCode op, uint8_t a, uint8_t b, uint8_t c, uint64_t data) {
    return current_->proto->emitABC_D64(op, a, b, c, data, currentLine_);
}

int Compiler::emitABx(OpCode op, uint8_t a, uint16_t bx) {
    return current_->proto->emitABx(op, a, bx, currentLine_);
}

int Compiler::emitAsBx(OpCode op, uint8_t a, int sbx) {
    return current_->proto->emitAsBx(op, a, sbx, currentLine_);
}

int Compiler::emitJump() {
    return current_->proto->emitJump(0, currentLine_);
}

void Compiler::patchJump(int jump_idx) {
    current_->proto->patchJump(jump_idx, current_->proto->currentPC());
}

void Compiler::emitReturn(int first_reg, int count) {
    emitABC(OP_RETURN, (uint8_t)first_reg, (uint8_t)(count + 1), 0);
}

int Compiler::emitLoadK(int reg, int const_idx) {
    return emitABx(OP_LOADK, (uint8_t)reg, (uint16_t)const_idx);
}

void Compiler::emitGetGlobal(int reg, const char* name) {
    if (state_) {
        int slot = state_->assignGlobalSlot(name, globals_);
        if (slot < 0) {
            had_error_ = true;
            return;
        }
        emitABx(OP_GETGLOBAL, (uint8_t)reg, (uint16_t)slot);
    } else {
        int ki = stringConstant(name);
        emitABx(OP_GETGLOBAL, (uint8_t)reg, (uint16_t)ki);
    }
}

// Enforce type locking on an assignment when both sides' types are known at
// compile time. nil is always assignable. Sets had_error_ — a lock violation
// is a compile error, not a diagnostic (it used to print and keep going,
// which let the script run anyway and exit 0).
bool Compiler::checkLockedAssignment(ValueType target_t, Expr* rhs, const char* name) {
    if (target_t == VAL_UNKNOWN || !rhs) return true;
    ValueType rhs_t = inferExprType(rhs);
    if (rhs_t == VAL_UNKNOWN || rhs_t == VAL_NIL || rhs_t == target_t) return true;
    compile_diag("Compile error [%s:%d]: cannot assign %s to variable '%s' "
            "locked to %s\n",
            current_->proto->source.c_str(), currentLine_,
            value_type_name(rhs_t), name, value_type_name(target_t));
    had_error_ = true;
    return false;
}

// The four builtins the compiler rewrites into dedicated opcodes. Their
// call sites never read the global slot, so overriding them could not take
// effect — reject the attempt instead of silently half-working.
bool Compiler::isIntrinsicBuiltin(const char* name) const {
    return strcmp(name, "size") == 0 || strcmp(name, "str") == 0 ||
           strcmp(name, "concat") == 0 || strcmp(name, "array_push") == 0;
}

void Compiler::emitSetGlobal(int reg, const char* name) {
    if (override_mode_ != MOBIUS_OVERRIDE_ERROR && isIntrinsicBuiltin(name)) {
        compile_diag("Compile error [%s:%d]: cannot override intrinsic builtin "
                "'%s' (its call sites compile to dedicated instructions)\n",
                current_->proto->source.c_str(), currentLine_, name);
        had_error_ = true;
        return;
    }
    if (state_) {
        int slot = state_->assignGlobalSlot(name, globals_);
        if (slot < 0) {
            had_error_ = true;
            return;
        }
        if (override_mode_ != MOBIUS_OVERRIDE_ERROR) {
            uint8_t a = (uint8_t)reg;
            if (override_mode_ == MOBIUS_OVERRIDE_WARN) a |= 0x80u;  // warn bit
            emitABx(OP_SETGLOBAL_FORCE, a, (uint16_t)slot);
        } else {
            emitABx(OP_SETGLOBAL, (uint8_t)reg, (uint16_t)slot);
        }
    } else {
        int ki = stringConstant(name);
        emitABx(OP_SETGLOBAL, (uint8_t)reg, (uint16_t)ki);
    }
}

bool Compiler::emitReadonlyGlobalConstant(int reg, const char* name) {
    if (!state_ || !name) return false;

    int slot = state_->findGlobalSlot(name, globals_);
    if (slot < 0) return false;

    Value value = state_->getGlobalValue(slot, globals_);
    if (!(value.flags & VAL_FLAG_DEFINED) || !(value.flags & VAL_FLAG_READONLY)) {
        return false;
    }

    switch (value.type) {
        case VAL_NIL:
        case VAL_BOOL:
        case VAL_INT64:
        case VAL_UINT64:
        case VAL_FLOAT64:
        case VAL_STRING:
            break;
        // NOT native functions: folding a builtin like `print` into a
        // constant binds every call site at compile time, making
        // override_behavior overrides invisible. Calls to builtins go
        // through the fused load-global-and-call path instead — one slot
        // load — so the override always takes effect.
        default:
            return false;
    }

    int ki = current_->proto->addConstant(value);
    if (ki < 0) {
        had_error_ = true;
        return false;
    }
    emitLoadK(reg, ki);
    return true;
}

// ============================================================================
// Type inference
// ============================================================================

ValueType Compiler::localType(int reg) {
    if (reg >= 0 && reg < (int)current_->locals.size())
        return current_->locals[reg].inferred_type;
    return VAL_UNKNOWN;
}

bool Compiler::localMayBeShared(int reg) {
    return reg >= 0 && reg < (int)current_->locals.size() && current_->locals[reg].maybe_shared;
}

ValueType Compiler::globalType(const char* name) {
    auto it = global_types_.find(name);
    if (it != global_types_.end()) return it->second;
    return VAL_UNKNOWN;
}

bool Compiler::globalMayBeShared(const char* name) {
    auto it = global_maybe_shared_.find(name);
    return it != global_maybe_shared_.end() && it->second;
}

ValueType Compiler::nativeReturnType(const char* name) {
    auto it = native_return_types_.find(name);
    if (it != native_return_types_.end()) return it->second;
    return VAL_UNKNOWN;
}

bool Compiler::callMayBeShared(CallExpr* expr) {
    if (!expr) return true;

    Expr* callee = expr->callee;
    if (callee->type != EXPR_VARIABLE) return true;

    const char* name = callee->as.variable.name.identifier;
    if (!name) return true;

    if (current_->proto->name == name &&
        current_->proto->return_type != VAL_UNKNOWN) {
        return current_->proto->return_maybe_shared;
    }

    ValueType native_type = nativeReturnType(name);
    if (native_type != VAL_UNKNOWN) return false;

    for (auto* p : current_->proto->protos) {
        if (p->name == name && p->return_type != VAL_UNKNOWN) {
            return p->return_maybe_shared;
        }
    }

    for (FunctionState* fs = current_->enclosing; fs; fs = fs->enclosing) {
        for (auto* p : fs->proto->protos) {
            if (p->name == name && p->return_type != VAL_UNKNOWN) {
                return p->return_maybe_shared;
            }
        }
    }

    return true;
}

bool Compiler::callArgsArePlain(CallExpr* expr, bool is_method) {
    if (!expr) return false;
    if (is_method) {
        Expr* self_expr = (expr->callee->type == EXPR_METHOD_DOT)
            ? expr->callee->as.table_dot.table
            : nullptr;
        if (!self_expr || exprMayBeShared(self_expr)) return false;
    }
    for (size_t i = 0; i < expr->arg_count; i++) {
        if (exprMayBeShared(expr->arguments[i])) return false;
    }
    return true;
}

Compiler::DirectCallTarget Compiler::resolveDirectCallTarget(const char* name) {
    DirectCallTarget target;
    if (!name) return target;

    if (current_->proto->name == name && current_->proto->upvalues.empty()) {
        target.valid = true;
        target.is_self = true;
        target.proto = current_->proto;
        target.proto_index = (uint16_t)BX_MASK;
        return target;
    }

    for (size_t i = 0; i < current_->proto->protos.size(); i++) {
        Prototype* proto = current_->proto->protos[i];
        if (!proto || !proto->upvalues.empty()) continue;
        if (readonly_function_globals_.find(proto->name) == readonly_function_globals_.end()) continue;
        if (proto->name == name) {
            if (i >= 0x8000) break;   // 0x8000 flags an extern target; leave room
            target.valid = true;
            target.proto = proto;
            target.proto_index = (uint16_t)i;
            return target;
        }
    }

    // A readonly global function defined in an enclosing scope (e.g. a sibling
    // top-level function). Its binding is stable, so dispatch straight to its
    // prototype instead of loading and refcounting the function value. The
    // target is owned by an enclosing prototype; borrow it via extern_protos and
    // flag the index with 0x8000.
    auto it = readonly_function_protos_.find(name);
    if (it != readonly_function_protos_.end() && it->second &&
        it->second->upvalues.empty()) {
        Prototype* proto = it->second;
        std::vector<Prototype*>& externs = current_->proto->extern_protos;
        size_t idx = externs.size();
        for (size_t i = 0; i < externs.size(); i++) {
            if (externs[i] == proto) { idx = i; break; }
        }
        if (idx == externs.size()) {
            if (externs.size() >= 0x8000) return target;   // out of index space
            externs.push_back(proto);
        }
        target.valid = true;
        target.proto = proto;
        target.proto_index = (uint16_t)(0x8000u | idx);
        return target;
    }

    return target;
}

bool Compiler::exprMayBeShared(Expr* expr) {
    if (!expr) return false;

    switch (expr->type) {
        case EXPR_LITERAL:
        case EXPR_BINARY:
        case EXPR_UNARY:
        case EXPR_INCREMENT:
        case EXPR_DECREMENT:
        case EXPR_ARRAY_LITERAL:
        case EXPR_TABLE_LITERAL:
        case EXPR_ENUM_ACCESS:
        case EXPR_FUNCTION:
        case EXPR_SPAWN:
            return false;

        case EXPR_VARIABLE: {
            const char* vname = expr->as.variable.name.identifier;
            int local = resolveLocal(vname);
            if (local >= 0) return localMayBeShared(local);
            int uv = resolveUpvalue(current_, vname);
            if (uv >= 0) return current_->proto->upvalues[uv].maybe_shared;
            return globalMayBeShared(vname);
        }

        case EXPR_ASSIGNMENT:
            return exprMayBeShared(expr->as.assignment.value);

        case EXPR_CALL:
            return callMayBeShared(&expr->as.call);
        case EXPR_AWAIT:
        case EXPR_ARRAY_INDEX:
        case EXPR_TABLE_INDEX:
        case EXPR_TABLE_DOT:
        case EXPR_METHOD_DOT:
        case EXPR_SHARED:
            return true;

        case EXPR_GROUPING:
            return exprMayBeShared(expr->as.grouping.expression);

        case EXPR_TERNARY:
            return exprMayBeShared(expr->as.ternary.then_expr) ||
                   exprMayBeShared(expr->as.ternary.else_expr);

        case EXPR_ATOMIC:
            return exprMayBeShared(expr->as.atomic.body);
    }

    return true;
}

ValueType Compiler::inferExprType(Expr* expr) {
    if (!expr) return VAL_UNKNOWN;

    switch (expr->type) {
        case EXPR_LITERAL: {
            ValueType t = expr->as.literal.value.type;
            return (t == VAL_NIL) ? VAL_UNKNOWN : t;
        }

        case EXPR_VARIABLE: {
            const char* vname = expr->as.variable.name.identifier;
            int local = resolveLocal(vname);
            if (local >= 0) return localType(local);
            int uv = resolveUpvalue(current_, vname);
            if (uv >= 0) return current_->proto->upvalues[uv].type;
            return globalType(vname);
        }

        case EXPR_BINARY: {
            BinaryExpr* bin = &expr->as.binary;
            switch (bin->op.type) {
                case TOKEN_PLUS: case TOKEN_MINUS: case TOKEN_STAR:
                case TOKEN_SLASH: case TOKEN_PERCENT: {
                    ValueType lt = inferExprType(bin->left);
                    ValueType rt = inferExprType(bin->right);
                    if (lt == VAL_INT64 && rt == VAL_INT64) return VAL_INT64;
                    if ((lt == VAL_FLOAT64 || lt == VAL_INT64) &&
                        (rt == VAL_FLOAT64 || rt == VAL_INT64)) {
                        if (lt == VAL_FLOAT64 || rt == VAL_FLOAT64) return VAL_FLOAT64;
                        return VAL_INT64;
                    }
                    if (bin->op.type == TOKEN_PLUS && lt == VAL_STRING && rt == VAL_STRING)
                        return VAL_STRING;
                    return VAL_UNKNOWN;
                }
                case TOKEN_LESS: case TOKEN_LESS_EQUAL:
                case TOKEN_GREATER: case TOKEN_GREATER_EQUAL:
                case TOKEN_EQUAL_EQUAL: case TOKEN_BANG_EQUAL:
                case TOKEN_IS:
                    return VAL_BOOL;
                case TOKEN_AMPERSAND: case TOKEN_PIPE: case TOKEN_CARET:
                case TOKEN_LEFT_SHIFT: case TOKEN_RIGHT_SHIFT:
                    return VAL_INT64;
                case TOKEN_AND: case TOKEN_OR: {
                    // Short-circuit ops yield an OPERAND value, not a bool
                    // (`x or "fallback"` is a string). Only claim BOOL when
                    // both sides are bool; agree on a common type otherwise.
                    ValueType l = inferExprType(expr->as.binary.left);
                    ValueType r = inferExprType(expr->as.binary.right);
                    return (l == r) ? l : VAL_UNKNOWN;
                }
                default:
                    return VAL_UNKNOWN;
            }
        }

        case EXPR_UNARY: {
            if (expr->as.unary.op.type == TOKEN_BANG) return VAL_BOOL;
            if (expr->as.unary.op.type == TOKEN_MINUS) return inferExprType(expr->as.unary.right);
            if (expr->as.unary.op.type == TOKEN_TILDE) return VAL_INT64;
            return VAL_UNKNOWN;
        }

        case EXPR_INCREMENT:
        case EXPR_DECREMENT: {
            // ++ and -- keep the variable's numeric type (they work on
            // floats and uint64 too), so the result is int64 only when the
            // variable is.
            const char* name = expr->as.increment.name.identifier;
            int local = resolveLocal(name);
            ValueType t = local >= 0 ? localType(local) : globalType(name);
            return type_is_numeric(t) ? t : VAL_UNKNOWN;
        }

        case EXPR_ARRAY_LITERAL:
            return VAL_ARRAY;

        case EXPR_TABLE_LITERAL:
            return VAL_TABLE;

        case EXPR_FUNCTION:
            return VAL_FUNCTION;

        case EXPR_SPAWN:
            return VAL_FUTURE;

        case EXPR_GROUPING:
            return inferExprType(expr->as.grouping.expression);

        case EXPR_TERNARY: {
            ValueType then_t = inferExprType(expr->as.ternary.then_expr);
            ValueType else_t = inferExprType(expr->as.ternary.else_expr);
            if (then_t == VAL_UNKNOWN) return else_t;
            if (else_t == VAL_UNKNOWN) return then_t;
            if (then_t == else_t) return then_t;
            return VAL_UNKNOWN;
        }

        case EXPR_CALL: {
            Expr* callee = expr->as.call.callee;
            if (callee->type == EXPR_VARIABLE) {
                const char* name = callee->as.variable.name.identifier;

                // Self-recursive call: use return type already set (from
                // declaration or earlier return statements in this function)
                if (current_->proto->name == name &&
                    current_->proto->return_type != VAL_UNKNOWN) {
                    return current_->proto->return_type;
                }

                // Check native function return types (stdlib globals)
                ValueType nrt = nativeReturnType(name);
                if (nrt != VAL_UNKNOWN) return nrt;

                // Check if it's a previously compiled function with known return type
                for (auto* p : current_->proto->protos) {
                    if (p->name == name && p->return_type != VAL_UNKNOWN) {
                        return p->return_type;
                    }
                }
                // Check enclosing scopes' prototypes
                for (FunctionState* fs = current_->enclosing; fs; fs = fs->enclosing) {
                    for (auto* p : fs->proto->protos) {
                        if (p->name == name && p->return_type != VAL_UNKNOWN) {
                            return p->return_type;
                        }
                    }
                }
            }
            return VAL_UNKNOWN;
        }

        case EXPR_ASSIGNMENT:
            return inferExprType(expr->as.assignment.value);

        default:
            return VAL_UNKNOWN;
    }
}

// ============================================================================
// Expression compilation
// ============================================================================

int Compiler::compileExpr(Expr* expr, int dest) {
    if (!expr) return -1;

    switch (expr->type) {
        case EXPR_LITERAL:
            return compileLiteral(&expr->as.literal, dest);
        case EXPR_VARIABLE:
            return compileVariable(&expr->as.variable, dest);
        case EXPR_BINARY:
            return compileBinary(&expr->as.binary, dest);
        case EXPR_UNARY:
            return compileUnary(&expr->as.unary, dest);
        case EXPR_ASSIGNMENT:
            return compileAssignment(&expr->as.assignment, dest);
        case EXPR_CALL:
            return compileCall(&expr->as.call, dest);
        case EXPR_GROUPING:
            return compileGrouping(&expr->as.grouping, dest);
        case EXPR_ARRAY_LITERAL:
            return compileArrayLiteral(&expr->as.array_literal, dest);
        case EXPR_ARRAY_INDEX:
            return compileArrayIndex(&expr->as.array_index, dest);
        case EXPR_TABLE_LITERAL:
            return compileTableLiteral(&expr->as.table_literal, dest);
        case EXPR_TABLE_INDEX:
            return compileTableIndex(&expr->as.table_index, dest);
        case EXPR_TABLE_DOT:
        case EXPR_METHOD_DOT:
            return compileTableDot(&expr->as.table_dot, dest);
        case EXPR_ENUM_ACCESS:
            return compileEnumAccess(&expr->as.enum_access, dest);
        case EXPR_INCREMENT:
        case EXPR_DECREMENT:
            return compileIncrement(&expr->as.increment, dest);
        case EXPR_TERNARY:
            return compileTernary(&expr->as.ternary, dest);
        case EXPR_FUNCTION:
            return compileFunctionExpr(&expr->as.function_expr, dest);
        case EXPR_SPAWN:
            return compileSpawn(&expr->as.spawn, dest);
        case EXPR_AWAIT:
            return compileAwait(&expr->as.await, dest);
        case EXPR_SHARED:
            return compileShared(&expr->as.shared, dest);
        case EXPR_ATOMIC:
            return compileAtomic(&expr->as.atomic, dest);
        default:
            compile_diag("Compile error [%s]: unknown expression type %d\n",
                    current_->proto->source.c_str(), expr->type);
            had_error_ = true;
            return -1;
    }
}

// --- Literal ---

int Compiler::compileLiteral(LiteralExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    const Value& v = expr->value;

    switch (v.type) {
        case VAL_NIL:
            emitABC(OP_LOADNIL, (uint8_t)reg, 0, 0);
            break;
        case VAL_BOOL:
            emitABC(OP_LOADBOOL, (uint8_t)reg, v.as.boolean ? 1 : 0, 0);
            break;
        case VAL_INT64: {
            int64_t iv = v.as.i64;
            if (iv >= -SBX16_BIAS && iv <= SBX16_BIAS) {
                emitAsBx(OP_LOADINT, (uint8_t)reg, (int)iv);
            } else {
                int ki = current_->proto->addIntConstant(iv);
                emitLoadK(reg, ki);
            }
            break;
        }
        case VAL_FLOAT64: {
            int ki = current_->proto->addFloatConstant(v.as.double_val);
            emitLoadK(reg, ki);
            break;
        }
        case VAL_STRING: {
            int ki = current_->proto->addStringConstant(v.as.string);
            emitLoadK(reg, ki);
            break;
        }
        case VAL_CHAR: {
            int ki = current_->proto->addConstant(v);
            emitLoadK(reg, ki);
            break;
        }
        default: {
            int ki = current_->proto->addConstant(v);
            emitLoadK(reg, ki);
            break;
        }
    }
    return reg;
}

// --- Variable ---

int Compiler::compileVariable(VariableExpr* expr, int dest) {
    const char* name = expr->name.identifier;

    // Try local
    int local = resolveLocal(name);
    if (local >= 0) {
        if (dest >= 0 && dest != local) {
            emitABC(OP_MOVE, (uint8_t)dest, (uint8_t)local, 0);
            return dest;
        }
        return local;
    }

    // Try upvalue
    int upvalue = resolveUpvalue(current_, name);
    if (upvalue >= 0) {
        int reg = (dest >= 0) ? dest : allocReg();
        emitABC(OP_GETUPVAL, (uint8_t)reg, (uint8_t)upvalue, 0);
        return reg;
    }

    // Check loop-invariant hoisted globals — emit a MOVE (not a
    // direct register return) so the caller's contiguous register
    // layout (e.g. for call frames) is preserved.
    for (auto it = hoisted_globals_stack_.rbegin(); it != hoisted_globals_stack_.rend(); ++it) {
        for (const auto& e : it->entries) {
            if (e.name == name) {
                int reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)e.reg, 0);
                return reg;
            }
        }
    }

    // Global — use flat slot index when state is available
    int reg = (dest >= 0) ? dest : allocReg();
    auto cit = const_values_.find(name);
    if (cit != const_values_.end()) {   // locals/upvalues were resolved above
        int ki = current_->proto->addConstant(cit->second);
        if (ki >= 0) {
            emitLoadK(reg, ki);
            return reg;
        }
    }
    if (emitReadonlyGlobalConstant(reg, name)) {
        return reg;
    }
    emitGetGlobal(reg, name);
    return reg;
}

int Compiler::compileUnwrappedExpr(Expr* expr, int dest) {
    if (!exprMayBeShared(expr)) {
        return compileExpr(expr, dest);
    }

    int raw_reg = compileExpr(expr);
    int reg = (dest >= 0) ? dest : allocReg();
    emitABC(OP_SHARED_LOAD, (uint8_t)reg, (uint8_t)raw_reg, 0);
    return reg;
}

// Try to represent an expression as an RK operand (constant pool ref or register).
// Returns true if the expression is a numeric literal that fits in the RK constant
// pool (index < 128). Sets *rk to the RK-encoded value. If false, the caller
// should compile normally to a register.
bool Compiler::tryExprAsRK(Expr* e, uint8_t* rk) {
    Value cv;
    if (!constantValueOf(e, &cv)) return false;
    const Value& v = cv;
    int ki = -1;
    if (v.type == VAL_INT64)
        ki = current_->proto->addIntConstant(v.as.i64);
    else if (v.type == VAL_UINT64)
        ki = current_->proto->addConstant(v);   // keep the type: as an int64
                                                 // 2^64-1 became -1

    else if (v.type == VAL_FLOAT64)
        ki = current_->proto->addFloatConstant(v.as.double_val);
    else
        return false;
    if (ki < 0 || ki > (int)RK_INDEX_MASK) return false;
    *rk = MAKE_RK((uint8_t)ki);
    return true;
}

// --- Binary ---

int Compiler::compileBinary(BinaryExpr* expr, int dest) {
    currentLine_ = expr->op.line;

    // Short-circuit logical operators
    if (expr->op.type == TOKEN_AND || expr->op.type == TOKEN_AND_AND) {
        return compileLogicalAnd(expr, dest);
    }
    if (expr->op.type == TOKEN_OR || expr->op.type == TOKEN_OR_OR) {
        return compileLogicalOr(expr, dest);
    }

    // Type-check operator: expr is type -> bool
    if (expr->op.type == TOKEN_IS) {
        int reg = (dest >= 0) ? dest : allocReg();
        int save = current_->free_reg;
        int val_reg = compileExpr(expr->left);
        uint8_t type_tag = (uint8_t)expr->right->as.literal.value.as.i64;

        emitABC(OP_TYPEIS, 1, (uint8_t)val_reg, type_tag);
        int jmp = emitJump();
        emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
        patchJump(jmp);
        emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);

        setFreeReg(save);
        if (dest < 0) {
            current_->free_reg = reg + 1;
            if (current_->free_reg > current_->max_reg)
                current_->max_reg = current_->free_reg;
        }
        return reg;
    }

    // Constant folding: evaluate operations on two literal operands at compile time
    Value fold_lv, fold_rv;
    if (constantValueOf(expr->left, &fold_lv) && constantValueOf(expr->right, &fold_rv)) {
        const Value& lv = fold_lv;
        const Value& rv = fold_rv;
        bool l_int = (lv.type == VAL_INT64 || lv.type == VAL_UINT64);
        bool r_int = (rv.type == VAL_INT64 || rv.type == VAL_UINT64);
        bool l_flt = (lv.type == VAL_FLOAT64);
        bool r_flt = (rv.type == VAL_FLOAT64);
        bool both_num = (l_int || l_flt) && (r_int || r_flt);

        if (both_num) {
            auto to_double = [](const Value& v) -> double {
                if (v.type == VAL_UINT64)  return (double)v.as.u64;
                if (v.type == VAL_INT64) return (double)v.as.i64;
                return v.as.double_val;
            };

            bool folded = false;
            Value result;

            switch (expr->op.type) {
                case TOKEN_PLUS:
                case TOKEN_MINUS:
                case TOKEN_STAR: {
                    if (l_int && r_int) {
                        int64_t a = lv.as.i64;
                        int64_t b = rv.as.i64;
                        int64_t r;
                        if (expr->op.type == TOKEN_PLUS)       r = a + b;
                        else if (expr->op.type == TOKEN_MINUS)  r = a - b;
                        else                                    r = a * b;
                        result = make_int64_value(r);
                    } else {
                        double a = to_double(lv), b = to_double(rv), r;
                        if (expr->op.type == TOKEN_PLUS)       r = a + b;
                        else if (expr->op.type == TOKEN_MINUS)  r = a - b;
                        else                                    r = a * b;
                        result = make_float_value(r);
                    }
                    folded = true;
                    break;
                }
                case TOKEN_SLASH: {
                    // Match the runtime: int / int is integer division
                    // (truncating, like OP_DIV_II). Division by zero and
                    // INT64_MIN / -1 are left for the runtime to report.
                    if (l_int && r_int) {
                        int64_t b = rv.as.i64;
                        if (b != 0 && !(b == -1 && lv.as.i64 == std::numeric_limits<int64_t>::min())) {
                            result = make_int64_value(lv.as.i64 / b);
                            folded = true;
                        }
                    } else {
                        double b = to_double(rv);
                        if (b != 0.0) {
                            result = make_float_value(to_double(lv) / b);
                            folded = true;
                        }
                    }
                    break;
                }
                case TOKEN_PERCENT: {
                    if (l_int && r_int) {
                        int64_t b = rv.as.i64;
                        // As with '/', leave INT64_MIN % -1 to the runtime.
                        if (b != 0 && b != -1) {
                            result = make_int64_value(lv.as.i64 % b);
                            folded = true;
                        }
                    } else {
                        double b = to_double(rv);
                        if (b != 0.0) {
                            result = make_float_value(fmod(to_double(lv), b));
                            folded = true;
                        }
                    }
                    break;
                }
                default: break;
            }

            if (folded) {
                int reg = (dest >= 0) ? dest : allocReg();
                if (result.type == VAL_BOOL) {
                    emitABC(OP_LOADBOOL, (uint8_t)reg, result.as.boolean ? 1 : 0, 0);
                } else if (result.type == VAL_INT64) {
                    int64_t iv = result.as.i64;
                    if (iv >= -SBX16_BIAS && iv <= SBX16_BIAS) {
                        emitAsBx(OP_LOADINT, (uint8_t)reg, (int)iv);
                    } else {
                        int ki = current_->proto->addIntConstant(iv);
                        emitLoadK(reg, ki);
                    }
                } else {
                    int ki = current_->proto->addFloatConstant(result.as.double_val);
                    emitLoadK(reg, ki);
                }
                return reg;
            }
        }

        // Comparison folding on numeric literals. Fold only pairs that
        // compare exactly in their own domain: widening int64 to double made
        // 2^53+1 == 2^53 fold to true. Mixed int/float pairs are left to the
        // runtime handlers, which compare exactly.
        bool same_int   = (lv.type == VAL_INT64  && rv.type == VAL_INT64);
        bool same_uint  = (lv.type == VAL_UINT64 && rv.type == VAL_UINT64);
        bool same_float = (l_flt && r_flt);
        if (same_int || same_uint || same_float) {
            bool folded = false;
            bool cmp_result = false;

            auto cmp = [&](auto a, auto b) -> void {
                switch (expr->op.type) {
                    case TOKEN_LESS:          cmp_result = a < b;  folded = true; break;
                    case TOKEN_LESS_EQUAL:    cmp_result = a <= b; folded = true; break;
                    case TOKEN_GREATER:       cmp_result = a > b;  folded = true; break;
                    case TOKEN_GREATER_EQUAL: cmp_result = a >= b; folded = true; break;
                    case TOKEN_EQUAL_EQUAL:   cmp_result = a == b; folded = true; break;
                    case TOKEN_BANG_EQUAL:    cmp_result = a != b; folded = true; break;
                    default: break;
                }
            };
            if (same_int)        cmp(lv.as.i64, rv.as.i64);
            else if (same_uint)  cmp(lv.as.u64, rv.as.u64);
            else                 cmp(lv.as.double_val, rv.as.double_val);

            if (folded) {
                int reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_LOADBOOL, (uint8_t)reg, cmp_result ? 1 : 0, 0);
                return reg;
            }
        }

        // Boolean logic folding
        if (lv.type == VAL_BOOL && rv.type == VAL_BOOL) {
            bool folded = false;
            bool logic_result = false;

            switch (expr->op.type) {
                case TOKEN_AND:
                case TOKEN_AND_AND:
                    logic_result = lv.as.boolean && rv.as.boolean;
                    folded = true;
                    break;
                case TOKEN_OR:
                case TOKEN_OR_OR:
                    logic_result = lv.as.boolean || rv.as.boolean;
                    folded = true;
                    break;
                default: break;
            }

            if (folded) {
                int reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_LOADBOOL, (uint8_t)reg, logic_result ? 1 : 0, 0);
                return reg;
            }
        }

        // String concatenation folding: "hello" + " world" => "hello world"
        if (lv.type == VAL_STRING && rv.type == VAL_STRING &&
            lv.as.string && rv.as.string && expr->op.type == TOKEN_PLUS) {
            if (rv.as.string->length > std::numeric_limits<size_t>::max() - lv.as.string->length) {
                compile_diag("Compile error [%s:%d]: string constant too large to fold\n",
                        current_->proto->source.c_str(), currentLine_);
                had_error_ = true;
                return -1;
            }
            size_t total = lv.as.string->length + rv.as.string->length;
            char* buf = (char*)malloc(total + 1);
            if (!buf) {
                compile_diag("Compile error [%s:%d]: out of memory folding string constant\n",
                        current_->proto->source.c_str(), currentLine_);
                had_error_ = true;
                return -1;
            }
            memcpy(buf, lv.as.string->data, lv.as.string->length);
            memcpy(buf + lv.as.string->length, rv.as.string->data, rv.as.string->length);
            buf[total] = '\0';

            MobiusString* folded_str = pool_->intern(buf);
            free(buf);

            int reg = (dest >= 0) ? dest : allocReg();
            int ki = current_->proto->addStringConstant(folded_str);
            emitLoadK(reg, ki);
            return reg;
        }
    }

    bool left_maybe_shared = exprMayBeShared(expr->left);
    bool right_maybe_shared = exprMayBeShared(expr->right);

    // `+` doubles as string concatenation. When either operand is provably a
    // string, the numeric fast paths below (ADDI immediates, ADDK inline
    // constants) must not fire — they emit integer/float ops that error at
    // runtime on a string operand ("n=" + 42 used to fail with "ADDI requires
    // numeric operand"). The generic OP_ADD handles concat.
    bool provably_string_concat =
        expr->op.type == TOKEN_PLUS &&
        (inferExprType(expr->left) == VAL_STRING ||
         inferExprType(expr->right) == VAL_STRING);

    // The immediate (ADDI ...) and inline-constant (ADDK ...) forms only
    // implement numeric arithmetic. On anything else they errored ("ADDI
    // requires numeric operand") or returned the constant (`s + 1.5` gave
    // 1.5), where the generic op concatenates strings and calls table
    // metamethods. Use them only when the other operand is provably numeric.
    bool left_numeric = type_is_numeric(inferExprType(expr->left));
    bool right_numeric = type_is_numeric(inferExprType(expr->right));
    // The immediate / and % forms do int64 or float arithmetic; a uint64
    // operand takes the generic instruction (exact, and it rejects a
    // negative int64 operand).
    if ((expr->op.type == TOKEN_SLASH || expr->op.type == TOKEN_PERCENT) &&
        (inferExprType(expr->left) == VAL_UINT64 || inferExprType(expr->right) == VAL_UINT64)) {
        left_numeric = right_numeric = false;
    }

    // Try arithmetic-with-immediate (AsBx format): R[A] = R[A] op sBx
    // sBx range is -SBX16_BIAS..SBX16_BIAS (±32767)
    if (!provably_string_concat) {
        OpCode imm_op = OP_NOP;
        switch (expr->op.type) {
            case TOKEN_PLUS:    imm_op = OP_ADDI; break;
            case TOKEN_MINUS:   imm_op = OP_SUBI; break;
            case TOKEN_STAR:    imm_op = OP_MULI; break;
            case TOKEN_SLASH:   imm_op = OP_DIVI; break;
            case TOKEN_PERCENT: imm_op = OP_MODI; break;
            default: break;
        }

        if (imm_op != OP_NOP) {
            auto try_imm = [](Expr* e, int* out) -> bool {
                if (e->type != EXPR_LITERAL) return false;
                const Value& v = e->as.literal.value;
                if (v.type != VAL_INT64) return false;
                int64_t iv = v.as.i64;
                if (iv < -SBX16_BIAS || iv > SBX16_BIAS) return false;
                *out = (int)iv;
                return true;
            };

            int imm;
            // Right operand is immediate: R[dest] = R[left] op imm
            if (left_numeric && try_imm(expr->right, &imm)) {
                int reg = (dest >= 0) ? dest : allocReg();
                int save_reg = current_->free_reg;
                int left_reg = compileUnwrappedExpr(expr->left, reg);
                if (left_reg != reg)
                    emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)left_reg, 0);
                emitAsBx(imm_op, (uint8_t)reg, imm);
                setFreeReg(save_reg);
                if (dest < 0) {
                    current_->free_reg = reg + 1;
                    if (current_->free_reg > current_->max_reg)
                        current_->max_reg = current_->free_reg;
                }
                return reg;
            }
            // Left operand is immediate (commutative ops only: + and *)
            if ((imm_op == OP_ADDI || imm_op == OP_MULI) && right_numeric &&
                try_imm(expr->left, &imm)) {
                int reg = (dest >= 0) ? dest : allocReg();
                int save_reg = current_->free_reg;
                int right_reg = compileUnwrappedExpr(expr->right, reg);
                if (right_reg != reg)
                    emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)right_reg, 0);
                emitAsBx(imm_op, (uint8_t)reg, imm);
                setFreeReg(save_reg);
                if (dest < 0) {
                    current_->free_reg = reg + 1;
                    if (current_->free_reg > current_->max_reg)
                        current_->max_reg = current_->free_reg;
                }
                return reg;
            }
        }
    }

    // Try inline-data constant opcode (*K): one register operand, one 64-bit
    // constant embedded in the instruction stream. Handles any numeric literal
    // regardless of range.
    if (!provably_string_concat) {
        OpCode k_op = OP_NOP;
        switch (expr->op.type) {
            case TOKEN_PLUS:    k_op = OP_ADDK; break;
            case TOKEN_MINUS:   k_op = OP_SUBK; break;
            case TOKEN_STAR:    k_op = OP_MULK; break;
            case TOKEN_SLASH:   k_op = OP_DIVK; break;
            case TOKEN_PERCENT: k_op = OP_MODK; break;
            default: break;
        }

        if (k_op != OP_NOP) {
            auto try_literal = [](Expr* e, uint64_t* out_raw, uint8_t* out_tag) -> bool {
                if (e->type != EXPR_LITERAL) return false;
                const Value& v = e->as.literal.value;
                if (v.type == VAL_INT64) {
                    uint64_t raw;
                    memcpy(&raw, &v.as.i64, 8);
                    *out_raw = raw;
                    *out_tag = (uint8_t)VAL_INT64;
                    return true;
                }
                if (v.type == VAL_FLOAT64) {
                    uint64_t raw;
                    memcpy(&raw, &v.as.double_val, 8);
                    *out_raw = raw;
                    *out_tag = (uint8_t)VAL_FLOAT64;
                    return true;
                }
                return false;
            };

            uint64_t raw;
            uint8_t tag;

            if (left_numeric && try_literal(expr->right, &raw, &tag)) {
                int reg = (dest >= 0) ? dest : allocReg();
                int save_reg = current_->free_reg;
                int src_reg = compileUnwrappedExpr(expr->left, reg);
                emitABC_D64(k_op, (uint8_t)reg, (uint8_t)src_reg, tag, raw);
                setFreeReg(save_reg);
                if (dest < 0) {
                    current_->free_reg = reg + 1;
                    if (current_->free_reg > current_->max_reg)
                        current_->max_reg = current_->free_reg;
                }
                return reg;
            }

            if ((k_op == OP_ADDK || k_op == OP_MULK) && right_numeric &&
                try_literal(expr->left, &raw, &tag)) {
                int reg = (dest >= 0) ? dest : allocReg();
                int save_reg = current_->free_reg;
                int src_reg = compileUnwrappedExpr(expr->right, reg);
                emitABC_D64(k_op, (uint8_t)reg, (uint8_t)src_reg, tag, raw);
                setFreeReg(save_reg);
                if (dest < 0) {
                    current_->free_reg = reg + 1;
                    if (current_->free_reg > current_->max_reg)
                        current_->max_reg = current_->free_reg;
                }
                return reg;
            }
        }
    }

    int reg = (dest >= 0) ? dest : allocReg();
    int save_reg = current_->free_reg;

    ValueType lt = inferExprType(expr->left);
    ValueType rt = inferExprType(expr->right);
    bool both_i64 = (lt == VAL_INT64 && rt == VAL_INT64);
    bool both_f64 = (lt == VAL_FLOAT64 && rt == VAL_FLOAT64);

    // The generic binary handlers (OP_ADD, OP_LT, OP_BAND, …) all unwrap their
    // operands via shared_unwrap. Only the type-specialized _II/_FF variants
    // assume already-unwrapped operands. So a maybe-shared operand needs an
    // explicit OP_SHARED_LOAD only when a specialized op will consume it;
    // otherwise the unwrap is redundant work the consuming op repeats.
    bool operands_need_unwrap = both_i64 || both_f64;
    auto compile_operand = [&](Expr* e) {
        return operands_need_unwrap ? compileUnwrappedExpr(e) : compileExpr(e);
    };

    // Try RK encoding: if either operand is a literal, reference it directly
    // from the constant pool instead of loading it into a register.
    uint8_t rk_left, rk_right;
    bool left_is_rk = !left_maybe_shared && tryExprAsRK(expr->left, &rk_left);
    bool right_is_rk = !right_maybe_shared && tryExprAsRK(expr->right, &rk_right);

    if (!left_is_rk) {
        rk_left = (uint8_t)compile_operand(expr->left);
    }
    if (!right_is_rk) {
        rk_right = (uint8_t)compile_operand(expr->right);
    }

    switch (expr->op.type) {
        case TOKEN_PLUS:
            emitABC(both_i64 ? OP_ADD_II : both_f64 ? OP_ADD_FF : OP_ADD,
                    (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_MINUS:
            emitABC(both_i64 ? OP_SUB_II : both_f64 ? OP_SUB_FF : OP_SUB,
                    (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_STAR:
            emitABC(both_i64 ? OP_MUL_II : both_f64 ? OP_MUL_FF : OP_MUL,
                    (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_SLASH:
            emitABC(both_i64 ? OP_DIV_II : both_f64 ? OP_DIV_FF : OP_DIV,
                    (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_PERCENT:
            emitABC(both_i64 ? OP_MOD_II : both_f64 ? OP_MOD_FF : OP_MOD,
                    (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_AMPERSAND:
            emitABC(OP_BAND, (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_PIPE:
            emitABC(OP_BOR, (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_CARET:
            emitABC(OP_BXOR, (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_LEFT_SHIFT:
            emitABC(OP_SHL, (uint8_t)reg, rk_left, rk_right);
            break;
        case TOKEN_RIGHT_SHIFT:
            emitABC(OP_SHR, (uint8_t)reg, rk_left, rk_right);
            break;

        // Comparison operators: emit comparison + conditional jump pattern
        case TOKEN_EQUAL_EQUAL: {
            OpCode cmp = both_i64 ? OP_EQ_II : both_f64 ? OP_EQ_FF : OP_EQ;
            emitABC(cmp, 1, rk_left, rk_right);
            int jmp = emitJump();
            emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
            patchJump(jmp);
            emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
            break;
        }
        case TOKEN_BANG_EQUAL: {
            OpCode cmp = both_i64 ? OP_EQ_II : both_f64 ? OP_EQ_FF : OP_EQ;
            emitABC(cmp, 0, rk_left, rk_right);
            int jmp = emitJump();
            emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
            patchJump(jmp);
            emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
            break;
        }
        case TOKEN_LESS: {
            OpCode cmp = both_i64 ? OP_LT_II : both_f64 ? OP_LT_FF : OP_LT;
            emitABC(cmp, 1, rk_left, rk_right);
            int jmp = emitJump();
            emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
            patchJump(jmp);
            emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
            break;
        }
        case TOKEN_LESS_EQUAL: {
            OpCode cmp = both_i64 ? OP_LE_II : both_f64 ? OP_LE_FF : OP_LE;
            emitABC(cmp, 1, rk_left, rk_right);
            int jmp = emitJump();
            emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
            patchJump(jmp);
            emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
            break;
        }
        case TOKEN_GREATER: {
            // a > b  =>  b < a
            OpCode cmp = both_i64 ? OP_LT_II : both_f64 ? OP_LT_FF : OP_LT;
            emitABC(cmp, 1, rk_right, rk_left);
            int jmp = emitJump();
            emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
            patchJump(jmp);
            emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
            break;
        }
        case TOKEN_GREATER_EQUAL: {
            // a >= b  =>  b <= a
            OpCode cmp = both_i64 ? OP_LE_II : both_f64 ? OP_LE_FF : OP_LE;
            emitABC(cmp, 1, rk_right, rk_left);
            int jmp = emitJump();
            emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 1);
            patchJump(jmp);
            emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
            break;
        }
        default:
            compile_diag("Compile error [%s:%d]: unknown binary operator %d\n",
                    current_->proto->source.c_str(), currentLine_, expr->op.type);
            had_error_ = true;
            break;
    }

    // Free temporaries used by left/right (restore to before we compiled them)
    setFreeReg(save_reg);
    if (dest < 0) {
        // We allocated reg ourselves, so it occupies one slot
        current_->free_reg = reg + 1;
        if (current_->free_reg > current_->max_reg)
            current_->max_reg = current_->free_reg;
    }

    return reg;
}

// --- Logical AND (short-circuit) ---

int Compiler::compileLogicalAnd(BinaryExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();

    compileExpr(expr->left, reg);
    emitABC(OP_TEST, (uint8_t)reg, 0, 0);  // if R[reg] is false, skip next
    int jmp_false = emitJump();              // jump to end (short-circuit)
    compileExpr(expr->right, reg);
    patchJump(jmp_false);

    return reg;
}

// --- Logical OR (short-circuit) ---

int Compiler::compileLogicalOr(BinaryExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();

    compileExpr(expr->left, reg);
    emitABC(OP_TEST, (uint8_t)reg, 0, 1);  // if R[reg] is true, skip next
    int jmp_true = emitJump();               // jump to end (short-circuit)
    compileExpr(expr->right, reg);
    patchJump(jmp_true);

    return reg;
}

// --- Unary ---

int Compiler::compileUnary(UnaryExpr* expr, int dest) {
    currentLine_ = expr->op.line;

    // Unary constant folding
    Value fold_v;
    if (constantValueOf(expr->right, &fold_v)) {
        const Value& v = fold_v;
        bool folded = false;
        Value result;

        switch (expr->op.type) {
            case TOKEN_MINUS:
                if (v.type == VAL_INT64) {
                    result = make_int64_value(-v.as.i64);
                    folded = true;
                } else if (v.type == VAL_FLOAT64) {
                    result = make_float_value(-v.as.double_val);
                    folded = true;
                }
                break;
            case TOKEN_BANG:
            case TOKEN_NOT:
                if (v.type == VAL_BOOL) {
                    result = make_bool_value(!v.as.boolean);
                    folded = true;
                } else if (v.type == VAL_NIL) {
                    result = make_bool_value(true);
                    folded = true;
                }
                break;
            case TOKEN_TILDE:
                if (v.type == VAL_INT64) {
                    result = make_int64_value(~v.as.i64);
                    folded = true;
                }
                break;
            case TOKEN_PLUS:
                if (v.type == VAL_INT64 || v.type == VAL_FLOAT64) {
                    result = v;
                    folded = true;
                }
                break;
            default: break;
        }

        if (folded) {
            LiteralExpr lit;
            lit.value = result;
            return compileLiteral(&lit, dest);
        }
    }

    int reg = (dest >= 0) ? dest : allocReg();

    int save_reg = current_->free_reg;
    int operand = compileExpr(expr->right);

    switch (expr->op.type) {
        case TOKEN_MINUS:
            emitABC(OP_UNM, (uint8_t)reg, (uint8_t)operand, 0);
            break;
        case TOKEN_BANG:
        case TOKEN_NOT:
            emitABC(OP_NOT, (uint8_t)reg, (uint8_t)operand, 0);
            break;
        case TOKEN_TILDE:
            emitABC(OP_BNOT, (uint8_t)reg, (uint8_t)operand, 0);
            break;
        case TOKEN_PLUS:
            // Unary plus is a no-op; just move if needed
            if (reg != operand)
                emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)operand, 0);
            break;
        default:
            compile_diag("Compile error [%s:%d]: unknown unary operator %d\n",
                    current_->proto->source.c_str(), currentLine_, expr->op.type);
            had_error_ = true;
            break;
    }

    setFreeReg(save_reg);
    if (dest < 0) {
        current_->free_reg = reg + 1;
        if (current_->free_reg > current_->max_reg)
            current_->max_reg = current_->free_reg;
    }
    return reg;
}

// --- Assignment ---

static int assignment_target_line(Expr* target) {
    if (!target) return 0;

    switch (target->type) {
        case EXPR_VARIABLE:
            return target->as.variable.name.line;
        case EXPR_TABLE_DOT:
        case EXPR_METHOD_DOT:
            return target->as.table_dot.key.line;
        case EXPR_ARRAY_INDEX:
            return assignment_target_line(target->as.array_index.array);
        case EXPR_TABLE_INDEX:
            return assignment_target_line(target->as.table_index.table);
        default:
            return 0;
    }
}

namespace {
bool type_prefers_plain_binding(ValueType type) {
    switch (type) {
        case VAL_BOOL:
        case VAL_INT64:
        case VAL_UINT64:
        case VAL_FLOAT64:
        case VAL_CHAR:
        case VAL_STRING:
            return true;
        default:
            return false;
    }
}

bool is_scalar_binary_context(TokenType op) {
    switch (op) {
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:
        case TOKEN_LESS:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER:
        case TOKEN_GREATER_EQUAL:
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:
        case TOKEN_AMPERSAND:
        case TOKEN_PIPE:
        case TOKEN_CARET:
        case TOKEN_LEFT_SHIFT:
        case TOKEN_RIGHT_SHIFT:
        case TOKEN_AND:
        case TOKEN_OR:
            return true;
        default:
            return false;
    }
}

bool is_scalar_unary_context(TokenType op) {
    switch (op) {
        case TOKEN_MINUS:
        case TOKEN_PLUS:
        case TOKEN_BANG:
        case TOKEN_NOT:
        case TOKEN_TILDE:
            return true;
        default:
            return false;
    }
}

bool expr_requires_shared_identity(Expr* expr, const char* name, bool scalar_context = false) {
    if (!expr) return false;

    switch (expr->type) {
        case EXPR_LITERAL:
        case EXPR_ENUM_ACCESS:
            return false;

        case EXPR_VARIABLE:
            return strcmp(expr->as.variable.name.identifier, name) == 0 && !scalar_context;

        case EXPR_GROUPING:
            return expr_requires_shared_identity(expr->as.grouping.expression, name, scalar_context);

        case EXPR_BINARY: {
            bool child_scalar = is_scalar_binary_context(expr->as.binary.op.type);
            return expr_requires_shared_identity(expr->as.binary.left, name, child_scalar) ||
                   expr_requires_shared_identity(expr->as.binary.right, name, child_scalar);
        }

        case EXPR_UNARY:
            return expr_requires_shared_identity(expr->as.unary.right, name,
                                                 is_scalar_unary_context(expr->as.unary.op.type));

        case EXPR_TERNARY:
            return expr_requires_shared_identity(expr->as.ternary.condition, name, true) ||
                   expr_requires_shared_identity(expr->as.ternary.then_expr, name, scalar_context) ||
                   expr_requires_shared_identity(expr->as.ternary.else_expr, name, scalar_context);

        case EXPR_ASSIGNMENT:
            if (expr->as.assignment.target->type == EXPR_VARIABLE &&
                strcmp(expr->as.assignment.target->as.variable.name.identifier, name) == 0) {
                return true;
            }
            return expr_requires_shared_identity(expr->as.assignment.target, name, false) ||
                   expr_requires_shared_identity(expr->as.assignment.value, name, false);

        case EXPR_INCREMENT:
        case EXPR_DECREMENT:
            return strcmp(expr->as.increment.name.identifier, name) == 0;

        case EXPR_CALL: {
            if (expr_requires_shared_identity(expr->as.call.callee, name, false)) return true;
            for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                if (expr_requires_shared_identity(expr->as.call.arguments[i], name, false)) return true;
            }
            return false;
        }

        case EXPR_ARRAY_LITERAL:
            for (size_t i = 0; i < expr->as.array_literal.element_count; i++) {
                if (expr_requires_shared_identity(expr->as.array_literal.elements[i], name, false)) return true;
            }
            return false;

        case EXPR_ARRAY_INDEX:
            return expr_requires_shared_identity(expr->as.array_index.array, name, false) ||
                   expr_requires_shared_identity(expr->as.array_index.index, name, true);

        case EXPR_TABLE_LITERAL:
            for (size_t i = 0; i < expr->as.table_literal.pair_count; i++) {
                TablePair& pair = expr->as.table_literal.pairs[i];
                if (pair.key && expr_requires_shared_identity(pair.key, name, false)) return true;
                if (expr_requires_shared_identity(pair.value, name, false)) return true;
            }
            return false;

        case EXPR_TABLE_INDEX:
            return expr_requires_shared_identity(expr->as.table_index.table, name, false) ||
                   expr_requires_shared_identity(expr->as.table_index.index, name, true);

        case EXPR_TABLE_DOT:
        case EXPR_METHOD_DOT:
            return expr_requires_shared_identity(expr->as.table_dot.table, name, false);

        case EXPR_FUNCTION:
        case EXPR_SPAWN:
        case EXPR_AWAIT:
        case EXPR_SHARED:
        case EXPR_ATOMIC:
            return true;
    }

    return true;
}

bool stmt_requires_shared_identity(Stmt* stmt, const char* name, ValueType return_type) {
    if (!stmt) return false;

    switch (stmt->type) {
        case STMT_EXPRESSION:
            return expr_requires_shared_identity(stmt->as.expression.expression, name, false);
        case STMT_PRINT:
            return expr_requires_shared_identity(stmt->as.print.expression, name, false);
        case STMT_VAR:
            return expr_requires_shared_identity(stmt->as.var.initializer, name, false);
        case STMT_BLOCK:
            for (size_t i = 0; i < stmt->as.block.count; i++) {
                if (stmt_requires_shared_identity(stmt->as.block.statements[i], name, return_type)) return true;
            }
            return false;
        case STMT_IF:
            return expr_requires_shared_identity(stmt->as.if_stmt.condition, name, true) ||
                   stmt_requires_shared_identity(stmt->as.if_stmt.then_branch, name, return_type) ||
                   stmt_requires_shared_identity(stmt->as.if_stmt.else_branch, name, return_type);
        case STMT_WHILE:
            return expr_requires_shared_identity(stmt->as.while_stmt.condition, name, true) ||
                   stmt_requires_shared_identity(stmt->as.while_stmt.body, name, return_type);
        case STMT_FOR:
            return stmt_requires_shared_identity(stmt->as.for_stmt.initializer, name, return_type) ||
                   expr_requires_shared_identity(stmt->as.for_stmt.condition, name, true) ||
                   expr_requires_shared_identity(stmt->as.for_stmt.increment, name, false) ||
                   stmt_requires_shared_identity(stmt->as.for_stmt.body, name, return_type);
        case STMT_RETURN:
            return expr_requires_shared_identity(stmt->as.return_stmt.value, name,
                                                 type_prefers_plain_binding(return_type));
        case STMT_SWITCH:
            if (expr_requires_shared_identity(stmt->as.switch_stmt.discriminant, name, false)) return true;
            for (size_t i = 0; i < stmt->as.switch_stmt.case_count; i++) {
                SwitchCase* case_clause = stmt->as.switch_stmt.cases[i];
                if (case_clause->guard && expr_requires_shared_identity(case_clause->guard, name, true)) return true;
                for (size_t j = 0; j < case_clause->body_count; j++) {
                    if (stmt_requires_shared_identity(case_clause->body[j], name, return_type)) return true;
                }
            }
            for (size_t i = 0; i < stmt->as.switch_stmt.default_body_count; i++) {
                if (stmt_requires_shared_identity(stmt->as.switch_stmt.default_body[i], name, return_type)) return true;
            }
            return false;
        case STMT_FOR_IN:
            return expr_requires_shared_identity(stmt->as.for_in_stmt.iterable, name, false) ||
                   stmt_requires_shared_identity(stmt->as.for_in_stmt.body, name, return_type);
        case STMT_TRY_CATCH:
            for (size_t i = 0; i < stmt->as.try_catch_stmt.try_body_count; i++) {
                if (stmt_requires_shared_identity(stmt->as.try_catch_stmt.try_body[i], name, return_type)) return true;
            }
            for (size_t i = 0; i < stmt->as.try_catch_stmt.catch_body_count; i++) {
                if (stmt_requires_shared_identity(stmt->as.try_catch_stmt.catch_body[i], name, return_type)) return true;
            }
            for (size_t i = 0; i < stmt->as.try_catch_stmt.finally_body_count; i++) {
                if (stmt_requires_shared_identity(stmt->as.try_catch_stmt.finally_body[i], name, return_type)) return true;
            }
            return false;
        case STMT_THROW:
            return expr_requires_shared_identity(stmt->as.throw_stmt.value, name, false);
        case STMT_FUNCTION: {
            // A nested function declaration that captures `name` must keep the
            // variable's shared-cell identity: otherwise the parameter is
            // unwrapped on entry and the closure captures a plain copy instead
            // of the shared cell (breaking shared write-through and atomic()).
            const FunctionStmt& fn = stmt->as.function;
            for (size_t p = 0; p < fn.param_count; p++) {
                if (strcmp(fn.params[p].identifier, name) == 0) return false; // shadowed
            }
            for (size_t i = 0; i < fn.body_count; i++) {
                if (stmt_requires_shared_identity(fn.body[i], name, fn.return_type)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

std::vector<bool> compute_param_shared_identity_flags(Token* params, size_t param_count,
                                                      const ValueType* param_types,
                                                      Stmt** body, size_t body_count,
                                                      ValueType return_type) {
    std::vector<bool> needs_identity(param_count, false);
    for (size_t i = 0; i < param_count; i++) {
        // A parameter declared with a scalar type can never hold a SharedCell:
        // param_unwrap_on_entry snapshots a shared argument at the call
        // boundary. Keeping the cell alive in the register would only force a
        // redundant OP_SHARED_LOAD at every use.
        if (param_types && type_prefers_plain_binding(param_types[i])) continue;

        const char* name = params[i].identifier;
        for (size_t j = 0; j < body_count; j++) {
            if (stmt_requires_shared_identity(body[j], name, return_type)) {
                needs_identity[i] = true;
                break;
            }
        }
    }
    return needs_identity;
}
} // namespace

int Compiler::compileAssignment(AssignmentExpr* expr, int dest) {
    currentLine_ = assignment_target_line(expr->target);
    if (expr->target->type == EXPR_VARIABLE) {
        rejectConstAssignment(expr->target->as.variable.name.identifier, currentLine_);
    }

    auto finish_assignment = [&](int save_reg, int value_reg) -> int {
        setFreeReg(save_reg);

        int result_reg;
        if (dest >= 0) {
            if (dest != value_reg) {
                emitABC(OP_MOVE, (uint8_t)dest, (uint8_t)value_reg, 0);
            }
            result_reg = dest;
        } else {
            result_reg = allocReg();
            if (result_reg != value_reg) {
                emitABC(OP_MOVE, (uint8_t)result_reg, (uint8_t)value_reg, 0);
            }
        }

        return result_reg;
    };

    // Compound assignment `a[i] op= v` / `t.k op= v`: the parser builds
    // `a[i] = a[i] op v` sharing the target node, which compiled the
    // container and key twice (so `arr[f()] += 5` called f twice and could
    // read one element and write another). With the container and key
    // already in registers, read the old value through them, apply op, and
    // store back. Returns -2 when the assignment is not compound.
    auto compile_compound = [&](int container_reg, uint8_t rk_key, OpCode set_op,
                                int save_reg) -> int {
        Expr* value = expr->value;
        if (value->type != EXPR_BINARY || value->as.binary.left != expr->target) return -2;
        OpCode arith;
        switch (value->as.binary.op.type) {
            case TOKEN_PLUS:    arith = OP_ADD; break;
            case TOKEN_MINUS:   arith = OP_SUB; break;
            case TOKEN_STAR:    arith = OP_MUL; break;
            case TOKEN_SLASH:   arith = OP_DIV; break;
            case TOKEN_PERCENT: arith = OP_MOD; break;
            default:            return -2;
        }
        int old_reg = allocReg();
        emitABC(OP_INDEX_GET, (uint8_t)old_reg, (uint8_t)container_reg, rk_key);
        uint8_t rk_rhs;
        if (!tryExprAsRK(value->as.binary.right, &rk_rhs)) {
            rk_rhs = (uint8_t)compileExpr(value->as.binary.right);
        }
        int result_reg = allocReg();
        emitABC(arith, (uint8_t)result_reg, (uint8_t)old_reg, rk_rhs);
        emitABC(set_op, (uint8_t)container_reg, rk_key, (uint8_t)result_reg);
        return finish_assignment(save_reg, result_reg);
    };

    auto compile_index_assignment = [&](Expr* container_expr, Expr* index_expr, OpCode set_op) -> int {
        int save_reg = current_->free_reg;
        int container_reg = compileExpr(container_expr);

        uint8_t rk_key;
        Value index_const;
        if (constantValueOf(index_expr, &index_const)) {
            // Deduplicated: addConstant() has no dedup, so every `a[0] = ...`
            // statement used to append a fresh pool entry, pushing RK indices
            // past the 127 limit in key-heavy functions.
            const Value& kv = index_const;
            int ki;
            if (kv.type == VAL_INT64)        ki = current_->proto->addIntConstant(kv.as.i64);
            else if (kv.type == VAL_FLOAT64) ki = current_->proto->addFloatConstant(kv.as.double_val);
            else if (kv.type == VAL_STRING && kv.as.string)
                ki = current_->proto->addStringConstant(kv.as.string);
            else                             ki = current_->proto->addConstant(kv);
            rk_key = makeRK(ki);
        } else {
            int key_reg = compileExpr(index_expr);
            rk_key = (uint8_t)key_reg;
        }

        int compound = compile_compound(container_reg, rk_key, set_op, save_reg);
        if (compound != -2) return compound;

        int value_reg = compileExpr(expr->value);
        emitABC(set_op, (uint8_t)container_reg, rk_key, (uint8_t)value_reg);

        return finish_assignment(save_reg, value_reg);
    };

    switch (expr->target->type) {
        case EXPR_VARIABLE: {
            const char* name = expr->target->as.variable.name.identifier;
            bool rhs_maybe_shared = exprMayBeShared(expr->value);

            int local = resolveLocal(name);
            if (local >= 0) {
                ValueType target_t = localType(local);
                ValueType rhs_t = inferExprType(expr->value);
                bool keep_plain = !current_->locals[local].maybe_shared &&
                                  rhs_maybe_shared &&
                                  type_prefers_plain_binding(target_t);

                checkLockedAssignment(target_t, expr->value, name);

                int save_reg = current_->free_reg;
                bool target_maybe_shared = keep_plain
                    ? false
                    : (current_->locals[local].maybe_shared || rhs_maybe_shared);
                current_->locals[local].maybe_shared = target_maybe_shared;
                int value_reg;
                if (target_maybe_shared) {
                    emitABC(OP_LOCK_SHARED, (uint8_t)local, 0, 0);
                    value_reg = compileExpr(expr->value);
                    emitABC(OP_SHARED_STORE, (uint8_t)local, (uint8_t)value_reg, 0);
                    emitABC(OP_UNLOCK_SHARED, (uint8_t)local, 0, 0);
                } else if (writesDestBeforeOperands(expr->value) &&
                           expr_mentions_name(expr->value, name)) {
                    // This right side writes its destination before reading
                    // all its operands, and it reads this variable, so it
                    // can't be built in the variable's own register
                    // (`a = [a[1], a[0]]` gave [nil, nil], `best = cand or
                    // best` lost `best`). Evaluate into a temporary, then
                    // move. Arithmetic and calls read operands first and keep
                    // the direct, fusable form.
                    int tmp = keep_plain ? compileUnwrappedExpr(expr->value)
                                         : compileExpr(expr->value);
                    if (tmp != local) emitABC(OP_MOVE, (uint8_t)local, (uint8_t)tmp, 0);
                    value_reg = local;
                } else if (keep_plain) {
                    value_reg = compileUnwrappedExpr(expr->value, local);
                } else {
                    value_reg = compileExpr(expr->value, local);
                }

                if (target_t != VAL_UNKNOWN && rhs_t == VAL_UNKNOWN) {
                    // The compiler typed this local (and compiles its uses
                    // with that type), so check against that type directly.
                    // The runtime tag is only set by TYPELOCK, which a local
                    // with an inferred type never gets: the tag was either
                    // unset (any type passed, so `x = 1.5` into an int64
                    // local slipped through to the integer fast paths) or
                    // left over from an earlier local in the same register
                    // (a false "cannot assign bool to variable of type
                    // table").
                    emitABC(OP_TYPECHECK_LOCKED, (uint8_t)local, (uint8_t)(target_t + 1), 0);
                    current_->proto->has_type_locks = true;
                }
                if (target_t == VAL_UNKNOWN) {
                    emitABC(OP_TYPECHECK_LOCKED, (uint8_t)local, 0, 0);
                    current_->proto->has_type_locks = true;
                }

                setFreeReg(save_reg);
                if (dest >= 0 && dest != local) {
                    emitABC(OP_MOVE, (uint8_t)dest, (uint8_t)local, 0);
                    return dest;
                }
                return local;
            }

            int upvalue = resolveUpvalue(current_, name);
            if (upvalue >= 0) {
                int save_reg = current_->free_reg;
                int lock_reg = allocReg();
                int reg = (dest >= 0) ? dest : allocReg();
                bool target_maybe_shared = current_->proto->upvalues[upvalue].maybe_shared || rhs_maybe_shared;
                current_->proto->upvalues[upvalue].maybe_shared = target_maybe_shared;
                emitABC(OP_GETUPVAL, (uint8_t)lock_reg, (uint8_t)upvalue, 0);
                if (target_maybe_shared) {
                    emitABC(OP_LOCK_SHARED, (uint8_t)lock_reg, 0, 0);
                }
                compileExpr(expr->value, reg);
                emitABC(OP_SETUPVAL, (uint8_t)reg, (uint8_t)upvalue, 0);
                if (target_maybe_shared) {
                    emitABC(OP_UNLOCK_SHARED, (uint8_t)lock_reg, 0, 0);
                }
                // finish_assignment, not `setFreeReg(save_reg); return reg`:
                // with no dest, reg sits above save_reg, so that freed the
                // register holding the result and the next expression
                // (`(u = 5) + h(7)`) overwrote it.
                return finish_assignment(save_reg, reg);
            }

            int save_reg = current_->free_reg;
            int lock_reg = allocReg();
            int reg = (dest >= 0) ? dest : allocReg();
            ValueType target_t = globalType(name);
            checkLockedAssignment(target_t, expr->value, name);
            if (target_t == VAL_UNKNOWN) {
                // First typed assignment locks the global, same as a local.
                ValueType rhs_t = inferExprType(expr->value);
                if (rhs_t != VAL_UNKNOWN && rhs_t != VAL_NIL)
                    global_types_[name] = rhs_t;
            }
            bool keep_plain = !globalMayBeShared(name) &&
                              rhs_maybe_shared &&
                              type_prefers_plain_binding(target_t);
            bool target_maybe_shared = keep_plain ? false : (globalMayBeShared(name) || rhs_maybe_shared);
            if (target_maybe_shared) {
                global_maybe_shared_[name] = true;
                emitGetGlobal(lock_reg, name);
                emitABC(OP_LOCK_SHARED, (uint8_t)lock_reg, 0, 0);
            }
            if (keep_plain) {
                compileUnwrappedExpr(expr->value, reg);
            } else {
                compileExpr(expr->value, reg);
            }
            emitSetGlobal(reg, name);
            if (target_maybe_shared) {
                emitABC(OP_UNLOCK_SHARED, (uint8_t)lock_reg, 0, 0);
            }
            return finish_assignment(save_reg, reg);   // see the upvalue case
        }

        case EXPR_ARRAY_INDEX: {
            OpCode set_op = (inferExprType(expr->target->as.array_index.array) == VAL_ARRAY)
                            ? OP_ASET : OP_INDEX_SET;
            return compile_index_assignment(expr->target->as.array_index.array,
                                            expr->target->as.array_index.index,
                                            set_op);
        }

        case EXPR_TABLE_INDEX:
            return compile_index_assignment(expr->target->as.table_index.table,
                                            expr->target->as.table_index.index,
                                            OP_INDEX_SET);

        case EXPR_TABLE_DOT: {
            int save_reg = current_->free_reg;
            int table_reg = compileExpr(expr->target->as.table_dot.table);
            int ki = stringConstant(expr->target->as.table_dot.key.identifier);
            uint8_t rk_key = makeRK(ki);
            int compound = compile_compound(table_reg, rk_key,
                                            IS_CONSTANT(rk_key) ? OP_SETFIELD : OP_INDEX_SET,
                                            save_reg);
            if (compound != -2) return compound;
            int value_reg = compileExpr(expr->value);
            // Existing-key overwrites take the inline SETFIELD probe; new
            // keys and every non-plain-table shape fall back to INDEX_SET
            // inside the handler. Register-spilled keys (>127 constants)
            // must use the generic op — SETFIELD reads B as a constant.
            emitABC(IS_CONSTANT(rk_key) ? OP_SETFIELD : OP_INDEX_SET,
                    (uint8_t)table_reg, rk_key, (uint8_t)value_reg);
            return finish_assignment(save_reg, value_reg);
        }

        default:
            compile_diag("Compile error [%s:%d]: invalid assignment target %d\n",
                    current_->proto->source.c_str(), currentLine_, expr->target->type);
            had_error_ = true;
            return -1;
    }
}

// --- Call ---

int Compiler::compileCall(CallExpr* expr, int dest) {
    currentLine_ = expr->paren.line;

    // Intrinsified builtins: lower calls to specific stdlib natives into
    // dedicated opcodes, skipping the whole native call frame (~60ns/call).
    // Sound because overriding a builtin global is a language error; a LOCAL
    // of the same name still shadows, checked below.
    if (expr->callee->type == EXPR_VARIABLE) {
        const char* fn_name = expr->callee->as.variable.name.identifier;
        bool local_shadow = false;
        if (fn_name) {
            for (FunctionState* fs = current_; fs && !local_shadow; fs = fs->enclosing)
                for (int i = (int)fs->locals.size() - 1; i >= 0; i--)
                    if (fs->locals[i].name == fn_name) { local_shadow = true; break; }
        }
        if (fn_name && !local_shadow) {
            if (expr->arg_count == 2 && strcmp(fn_name, "array_push") == 0) {
                int save = current_->free_reg;
                int arr_reg = compileExpr(expr->arguments[0]);
                int val_reg = compileExpr(expr->arguments[1]);
                emitABC(OP_ARRAY_PUSH, (uint8_t)arr_reg, (uint8_t)val_reg, 0);
                setFreeReg(save);
                int result_reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_LOADNIL, (uint8_t)result_reg, 0, 0);
                return result_reg;
            }
            if (expr->arg_count == 1 && strcmp(fn_name, "size") == 0) {
                int save = current_->free_reg;
                int arg_reg = compileExpr(expr->arguments[0]);
                setFreeReg(save);
                int result_reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_SIZE, (uint8_t)result_reg, (uint8_t)arg_reg, 0);
                return result_reg;
            }
            if (expr->arg_count == 1 && strcmp(fn_name, "str") == 0) {
                // Tables keep the native path (__tostring metamethod).
                ValueType at = inferExprType(expr->arguments[0]);
                if (at != VAL_UNKNOWN && at != VAL_TABLE && at != VAL_SHARED_CELL) {
                    int save = current_->free_reg;
                    int arg_reg = compileExpr(expr->arguments[0]);
                    setFreeReg(save);
                    int result_reg = (dest >= 0) ? dest : allocReg();
                    emitABC(OP_TOSTR, (uint8_t)result_reg, (uint8_t)arg_reg, 0);
                    return result_reg;
                }
            }
            if (expr->arg_count == 2 && strcmp(fn_name, "concat") == 0) {
                int save = current_->free_reg;
                int a_reg = compileExpr(expr->arguments[0]);
                int b_reg = compileExpr(expr->arguments[1]);
                setFreeReg(save);
                int result_reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_CONCAT2, (uint8_t)result_reg, (uint8_t)a_reg, (uint8_t)b_reg);
                return result_reg;
            }
        }
    }

    int base = current_->free_reg;
    int func_reg = allocReg();

    bool is_method = (expr->callee->type == EXPR_METHOD_DOT);
    bool use_plain_call = callArgsArePlain(expr, is_method);

    DirectCallTarget direct_target;
    bool use_direct_call = false;
    if (!is_method && expr->callee->type == EXPR_VARIABLE) {
        const char* name = expr->callee->as.variable.name.identifier;
        bool shadowed = false;
        for (FunctionState* fs = current_; fs && !shadowed; fs = fs->enclosing) {
            for (int i = (int)fs->locals.size() - 1; i >= 0; i--) {
                if (fs->locals[i].name == name) {
                    shadowed = true;
                    break;
                }
            }
        }
        if (!shadowed) {
            direct_target = resolveDirectCallTarget(name);
            use_direct_call = direct_target.valid;
        }
        // A direct call never loads the function into its register. With an
        // argument count outside the target's range, compile an ordinary
        // call instead, which loads the function and reports the count
        // ("expects N arguments"); deciding later left the register nil
        // ("Attempt to call a non-function value").
        if (use_direct_call) {
            const Prototype* target = direct_target.proto;
            int total = target->num_params;
            int required = target->min_params < 0 ? total : target->min_params;
            int passed = (int)expr->arg_count;
            if (passed < required || passed > total) use_direct_call = false;
        }
    }

    if (use_direct_call) {
        // Arguments still live in the normal call frame layout: R[A+1..].
        // Check provable argument types against the target's parameter
        // annotations. The body TRUSTS annotations (it compiles them into
        // type-specialized instructions), so a wrong-typed argument that
        // slipped through would compute silent garbage — catch what we can
        // prove here, at zero runtime cost. Dynamic calls (through function
        // values) cannot be checked and are documented as unchecked.
        const auto& hints = direct_target.proto->param_type_hints;
        for (size_t i = 0; i < expr->arg_count && i < hints.size(); i++) {
            ValueType want = (ValueType)hints[i];
            if (want == VAL_UNKNOWN) continue;
            ValueType got = inferExprType(expr->arguments[i]);
            if (got == VAL_UNKNOWN || got == VAL_NIL || got == want) continue;
            compile_diag("Compile error [%s:%d]: argument %zu of '%s' is %s, "
                    "but the parameter is annotated %s\n",
                    current_->proto->source.c_str(), currentLine_, i + 1,
                    direct_target.proto->name.empty() ? "anonymous"
                                                      : direct_target.proto->name.c_str(),
                    value_type_name(got), value_type_name(want));
            had_error_ = true;
        }
    } else if (is_method) {
        TableDotExpr* dot = &expr->callee->as.table_dot;
        int tbl_reg = compileExpr(dot->table);
        int ki = stringConstant(dot->key.identifier);
        uint8_t rk_key = makeRK(ki);
        emitABC(OP_SELF, (uint8_t)func_reg, (uint8_t)tbl_reg, rk_key);
        setFreeReg(func_reg + 2);
    } else if (expr->callee->type == EXPR_TABLE_DOT) {
        compileTableDot(&expr->callee->as.table_dot, func_reg);
    } else {
        compileExpr(expr->callee, func_reg);
    }

    for (size_t i = 0; i < expr->arg_count; i++) {
        int arg_reg = allocReg();
        compileExpr(expr->arguments[i], arg_reg);
    }

    // A direct call to a function with default parameters passes nil for
    // the omitted ones, so the call sees its full parameter count. (A count
    // outside the allowed range took the ordinary call above.)
    size_t passed = expr->arg_count;
    if (use_direct_call && !is_method) {
        int total = direct_target.proto->num_params;
        for (; (int)passed < total; passed++) {
            int pad = allocReg();
            emitABC(OP_LOADNIL, (uint8_t)pad, 0, 0);
        }
    }

    int nargs = (int)passed + 1 + (is_method ? 1 : 0);  // B = nargs + 1, +1 for self
    int nresults = 2;                       // C = nresults + 1 (1 result)

    if (use_direct_call) {
        OpCode direct_op = use_plain_call ? OP_CALL_DIRECT_PLAIN : OP_CALL_DIRECT;
        emitABx(direct_op, (uint8_t)func_reg, direct_target.proto_index);
        emitABC(use_plain_call ? OP_CALL_PLAIN : OP_CALL,
                (uint8_t)func_reg, (uint8_t)nargs, (uint8_t)nresults);
    } else {
        emitABC(use_plain_call ? OP_CALL_PLAIN : OP_CALL,
                (uint8_t)func_reg, (uint8_t)nargs, (uint8_t)nresults);
    }

    // After call, result is in func_reg. Free temporaries.
    setFreeReg(base);

    int result_reg;
    if (dest >= 0) {
        if (dest != func_reg) {
            emitABC(OP_MOVE, (uint8_t)dest, (uint8_t)func_reg, 0);
        }
        result_reg = dest;
    } else {
        result_reg = allocReg();
        if (result_reg != func_reg) {
            emitABC(OP_MOVE, (uint8_t)result_reg, (uint8_t)func_reg, 0);
        }
    }

    return result_reg;
}

// --- Tail Call ---

void Compiler::compileTailCall(CallExpr* expr) {
    currentLine_ = expr->paren.line;
    int base = current_->free_reg;
    int func_reg = allocReg();

    bool is_method = (expr->callee->type == EXPR_METHOD_DOT);

    if (is_method) {
        TableDotExpr* dot = &expr->callee->as.table_dot;
        int tbl_reg = compileExpr(dot->table);
        int ki = stringConstant(dot->key.identifier);
        uint8_t rk_key = makeRK(ki);
        emitABC(OP_SELF, (uint8_t)func_reg, (uint8_t)tbl_reg, rk_key);
        setFreeReg(func_reg + 2);
    } else if (expr->callee->type == EXPR_TABLE_DOT) {
        compileTableDot(&expr->callee->as.table_dot, func_reg);
    } else {
        compileExpr(expr->callee, func_reg);
    }

    for (size_t i = 0; i < expr->arg_count; i++) {
        int arg_reg = allocReg();
        compileExpr(expr->arguments[i], arg_reg);
    }

    int nargs = (int)expr->arg_count + 1 + (is_method ? 1 : 0);
    emitABC(OP_TAILCALL, (uint8_t)func_reg, (uint8_t)nargs, 0);
    setFreeReg(base);
}

// --- Grouping ---

int Compiler::compileGrouping(GroupingExpr* expr, int dest) {
    return compileExpr(expr->expression, dest);
}

// --- Array literal ---

int Compiler::compileArrayLiteral(ArrayLiteralExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    emitABC(OP_NEWARRAY, (uint8_t)reg, (uint8_t)(expr->element_count & 0xFF), 0);

    for (size_t i = 0; i < expr->element_count; i++) {
        int save = current_->free_reg;
        int val_reg = compileExpr(expr->elements[i]);

        int ki = current_->proto->addIntConstant((int64_t)i);
        emitABC(OP_INDEX_SET, (uint8_t)reg, makeRK(ki), (uint8_t)val_reg);
        setFreeReg(save);
    }

    return reg;
}

// --- Array index ---

int Compiler::compileArrayIndex(ArrayIndexExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    int save = current_->free_reg;

    // Take the array fast path when the container's type is statically known to
    // be an array; OP_AGET falls back to INDEX_GET for anything else, so an
    // over-optimistic inference is still correct.
    OpCode get_op = (inferExprType(expr->array) == VAL_ARRAY) ? OP_AGET : OP_INDEX_GET;

    int arr_reg = compileExpr(expr->array);
    int idx_reg = compileExpr(expr->index);

    emitABC(get_op, (uint8_t)reg, (uint8_t)arr_reg, (uint8_t)idx_reg);

    setFreeReg(save);
    if (dest < 0) {
        current_->free_reg = reg + 1;
        if (current_->free_reg > current_->max_reg)
            current_->max_reg = current_->free_reg;
    }
    return reg;
}

// --- Table literal ---

int Compiler::compileTableLiteral(TableLiteralExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    emitABC(OP_NEWTABLE, (uint8_t)reg, 0, (uint8_t)(expr->pair_count & 0xFF));

    for (size_t i = 0; i < expr->pair_count; i++) {
        TablePair& pair = expr->pairs[i];
        int save = current_->free_reg;

        uint8_t rk_key;
        if (pair.key && pair.key->type == EXPR_LITERAL &&
            pair.key->as.literal.value.type == VAL_STRING) {
            int ki = current_->proto->addStringConstant(
                pair.key->as.literal.value.as.string);
            rk_key = makeRK(ki);
        } else if (pair.key) {
            int key_reg = compileExpr(pair.key);
            rk_key = (uint8_t)key_reg;
        } else {
            int ki = current_->proto->addIntConstant((int64_t)i);
            rk_key = makeRK(ki);
        }

        int val_reg = compileExpr(pair.value);
        emitABC(OP_INDEX_SET, (uint8_t)reg, rk_key, (uint8_t)val_reg);

        setFreeReg(save);
    }

    return reg;
}

// --- Table index ---

int Compiler::compileTableIndex(TableIndexExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    int save = current_->free_reg;

    int tbl_reg = compileExpr(expr->table);
    int idx_reg = compileExpr(expr->index);

    emitABC(OP_INDEX_GET, (uint8_t)reg, (uint8_t)tbl_reg, (uint8_t)idx_reg);

    setFreeReg(save);
    if (dest < 0) {
        current_->free_reg = reg + 1;
        if (current_->free_reg > current_->max_reg)
            current_->max_reg = current_->free_reg;
    }
    return reg;
}

// --- Table dot access ---

int Compiler::compileTableDot(TableDotExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    int save = current_->free_reg;

    bool is_enum = false;
    if (expr->table && expr->table->type == EXPR_VARIABLE) {
        const char* name = expr->table->as.variable.name.identifier;
        if (name && enum_names_.count(name)) {
            is_enum = true;
        }
    }

    int tbl_reg = compileExpr(expr->table);
    int ki = stringConstant(expr->key.identifier);
    uint8_t rk_key = makeRK(ki);

    if (is_enum) {
        emitABC(OP_GETENUM, (uint8_t)reg, (uint8_t)tbl_reg, rk_key);
    } else if (IS_CONSTANT(rk_key)) {
        // Constant-string field read: the GETFIELD fast path probes the
        // table inline and falls back to the generic INDEX_GET handler for
        // every other shape (shared cell, metatable miss, non-table).
        // Only sound when the key operand really is an RK constant —
        // makeRK spills to a register past 127 constants.
        emitABC(OP_GETFIELD, (uint8_t)reg, (uint8_t)tbl_reg, rk_key);
    } else {
        emitABC(OP_INDEX_GET, (uint8_t)reg, (uint8_t)tbl_reg, rk_key);
    }

    setFreeReg(save);
    if (dest < 0) {
        current_->free_reg = reg + 1;
        if (current_->free_reg > current_->max_reg)
            current_->max_reg = current_->free_reg;
    }
    return reg;
}

// --- Enum access ---

int Compiler::compileEnumAccess(EnumAccessExpr* expr, int dest) {
    int reg = (dest >= 0) ? dest : allocReg();
    int save = current_->free_reg;

    char enum_var[256];
    snprintf(enum_var, sizeof(enum_var), "__enum_%s", expr->enum_name.identifier);
    const char* interned = pool_->intern(enum_var)->data;

    int enum_reg = allocReg();
    emitGetGlobal(enum_reg, interned);

    int member_ki = stringConstant(expr->member_name.identifier);
    emitABC(OP_GETENUM, (uint8_t)reg, (uint8_t)enum_reg, makeRK(member_ki));

    setFreeReg(save);
    if (dest < 0) {
        current_->free_reg = reg + 1;
        if (current_->free_reg > current_->max_reg)
            current_->max_reg = current_->free_reg;
    }
    return reg;
}

// --- Increment/Decrement ---

int Compiler::compileIncrement(IncrementExpr* expr, int dest) {
    currentLine_ = expr->op.line;
    const char* name = expr->name.identifier;
    rejectConstAssignment(name, currentLine_);

    int local = resolveLocal(name);
    OpCode op = expr->is_increment ? OP_INC : OP_DEC;

    if (local >= 0) {
        int save = current_->free_reg;

        // Plain (provably non-shared) local: increment in place. The general
        // path below exists only because a shared binding needs the value
        // moved through its cell under a lock — for an ordinary loop counter
        // it emitted a 5-7 instruction LOCK/LOAD/OP/STORE/UNLOCK sequence
        // where one OP_INC suffices.
        if (!localMayBeShared(local)) {
            if (expr->is_prefix) {
                emitABC(op, (uint8_t)local, (uint8_t)local, 0);
                if (dest >= 0 && dest != local) {
                    emitABC(OP_MOVE, (uint8_t)dest, (uint8_t)local, 0);
                    return dest;
                }
                return local;
            } else {
                int reg = (dest >= 0) ? dest : allocReg();
                emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)local, 0);   // old value
                emitABC(op, (uint8_t)local, (uint8_t)local, 0);
                if (dest < 0) setFreeReg(reg + 1);
                else setFreeReg(save);
                return reg;
            }
        }

        if (expr->is_prefix) {
            int result_reg = (dest >= 0) ? dest : allocReg();
            emitABC(OP_LOCK_SHARED, (uint8_t)local, 0, 0);
            emitABC(OP_SHARED_LOAD, (uint8_t)result_reg, (uint8_t)local, 0);
            emitABC(op, (uint8_t)result_reg, (uint8_t)result_reg, 0);
            emitABC(OP_SHARED_STORE, (uint8_t)local, (uint8_t)result_reg, 0);
            emitABC(OP_UNLOCK_SHARED, (uint8_t)local, 0, 0);
            if (dest < 0) setFreeReg(result_reg + 1);
            else setFreeReg(save);
            return result_reg;
        } else {
            int reg = (dest >= 0) ? dest : allocReg();
            int work_reg = allocReg();
            emitABC(OP_LOCK_SHARED, (uint8_t)local, 0, 0);
            emitABC(OP_SHARED_LOAD, (uint8_t)reg, (uint8_t)local, 0);
            emitABC(OP_SHARED_LOAD, (uint8_t)work_reg, (uint8_t)local, 0);
            emitABC(op, (uint8_t)work_reg, (uint8_t)work_reg, 0);
            emitABC(OP_SHARED_STORE, (uint8_t)local, (uint8_t)work_reg, 0);
            emitABC(OP_UNLOCK_SHARED, (uint8_t)local, 0, 0);
            if (dest < 0) setFreeReg(reg + 1);
            else setFreeReg(save);
            return reg;
        }
    }

    // Captured variable (upvalue): load, modify, store through the upvalue.
    // This case was missing, so `c++` on a captured `c` fell through to the
    // global path: it incremented a global of the same name (or failed with
    // "Undefined variable") and left the captured value unchanged.
    int upvalue = resolveUpvalue(current_, name);
    if (upvalue >= 0) {
        int save = current_->free_reg;
        int reg = (dest >= 0) ? dest : allocReg();
        int cell_reg = allocReg();
        int work_reg = allocReg();
        bool shared = current_->proto->upvalues[upvalue].maybe_shared;
        emitABC(OP_GETUPVAL, (uint8_t)cell_reg, (uint8_t)upvalue, 0);
        if (shared) emitABC(OP_LOCK_SHARED, (uint8_t)cell_reg, 0, 0);
        emitABC(OP_SHARED_LOAD, (uint8_t)reg, (uint8_t)cell_reg, 0);   // the old value
        if (expr->is_prefix) {
            emitABC(op, (uint8_t)reg, (uint8_t)reg, 0);
            emitABC(OP_SETUPVAL, (uint8_t)reg, (uint8_t)upvalue, 0);
        } else {
            emitABC(OP_MOVE, (uint8_t)work_reg, (uint8_t)reg, 0);
            emitABC(op, (uint8_t)work_reg, (uint8_t)work_reg, 0);
            emitABC(OP_SETUPVAL, (uint8_t)work_reg, (uint8_t)upvalue, 0);
        }
        if (shared) emitABC(OP_UNLOCK_SHARED, (uint8_t)cell_reg, 0, 0);
        if (dest < 0) setFreeReg(reg + 1);
        else setFreeReg(save);
        return reg;
    }

    // Global increment: load, modify, store
    int save = current_->free_reg;
    int reg = (dest >= 0) ? dest : allocReg();
    int tmp = allocReg();

    // Plain (provably non-shared) global: skip the shared-cell lock protocol.
    if (!globalMayBeShared(name)) {
        if (expr->is_prefix) {
            emitGetGlobal(reg, name);
            emitABC(op, (uint8_t)reg, (uint8_t)reg, 0);
            emitSetGlobal(reg, name);
        } else {
            emitGetGlobal(reg, name);
            emitABC(OP_MOVE, (uint8_t)tmp, (uint8_t)reg, 0);
            emitABC(op, (uint8_t)tmp, (uint8_t)tmp, 0);
            emitSetGlobal(tmp, name);
        }
        if (dest < 0) setFreeReg(reg + 1);
        else setFreeReg(save);
        return reg;
    }

    emitGetGlobal(tmp, name);
    emitABC(OP_LOCK_SHARED, (uint8_t)tmp, 0, 0);
    if (expr->is_prefix) {
        emitABC(OP_SHARED_LOAD, (uint8_t)reg, (uint8_t)tmp, 0);
        emitABC(op, (uint8_t)reg, (uint8_t)reg, 0);
        emitSetGlobal(reg, name);
    } else {
        emitABC(OP_SHARED_LOAD, (uint8_t)reg, (uint8_t)tmp, 0);
        emitABC(OP_SHARED_LOAD, (uint8_t)tmp, (uint8_t)tmp, 0);
        emitABC(op, (uint8_t)tmp, (uint8_t)tmp, 0);
        emitSetGlobal(tmp, name);
    }
    emitGetGlobal(tmp, name);
    emitABC(OP_UNLOCK_SHARED, (uint8_t)tmp, 0, 0);
    if (dest < 0) setFreeReg(reg + 1);
    else setFreeReg(save);
    return reg;
}

// ============================================================================
// Statement compilation
// ============================================================================

void Compiler::compileStmt(Stmt* stmt) {
    if (!stmt) return;

    switch (stmt->type) {
        case STMT_EXPRESSION:
            compileExpressionStmt(&stmt->as.expression);
            break;
        case STMT_PRINT:
            compilePrintStmt(&stmt->as.print);
            break;
        case STMT_VAR:
            compileVarStmt(&stmt->as.var);
            break;
        case STMT_BLOCK:
            compileBlockStmt(&stmt->as.block);
            break;
        case STMT_IF:
            compileIfStmt(&stmt->as.if_stmt);
            break;
        case STMT_WHILE:
            compileWhileStmt(&stmt->as.while_stmt);
            break;
        case STMT_FOR:
            compileForStmt(&stmt->as.for_stmt);
            break;
        case STMT_FUNCTION:
            compileFunctionStmt(&stmt->as.function);
            break;
        case STMT_RETURN:
            compileReturnStmt(&stmt->as.return_stmt);
            unreachable_ = true;
            break;
        case STMT_SWITCH:
            compileSwitchStmt(&stmt->as.switch_stmt);
            break;
        case STMT_BREAK:
            currentLine_ = stmt->as.break_stmt.keyword.line;
            compileBreakStmt();
            unreachable_ = true;
            break;
        case STMT_CONTINUE:
            currentLine_ = stmt->as.continue_stmt.keyword.line;
            compileContinueStmt();
            unreachable_ = true;
            break;
        case STMT_IMPORT:
            compileImportStmt(&stmt->as.import_stmt);
            break;
        case STMT_ENUM:
            compileEnumStmt(&stmt->as.enum_stmt);
            break;
        case STMT_STRUCT:
            compileStructStmt(&stmt->as.struct_stmt);
            break;
        case STMT_PRAGMA:
            compilePragmaStmt(&stmt->as.pragma_stmt);
            break;
        case STMT_FOR_IN:
            compileForInStmt(&stmt->as.for_in_stmt);
            break;
        case STMT_TRY_CATCH:
            compileTryCatchStmt(&stmt->as.try_catch_stmt);
            break;
        case STMT_THROW:
            compileThrowStmt(&stmt->as.throw_stmt);
            unreachable_ = true;
            break;
        case STMT_YIELD:
            currentLine_ = stmt->as.throw_stmt.keyword.line; // make_yield_stmt stores the keyword here
            emitABC(OP_YIELD, 0, 0, 0);
            break;
        default:
            compile_diag("Compile error [%s]: unknown statement type %d\n",
                    current_->proto->source.c_str(), stmt->type);
            had_error_ = true;
            break;
    }
}

void Compiler::compileBlock(Stmt** stmts, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (unreachable_) break;
        compileStmt(stmts[i]);
    }
}

// --- Expression statement ---

void Compiler::compileExpressionStmt(ExpressionStmt* stmt) {
    int save = current_->free_reg;
    compileExpr(stmt->expression);
    setFreeReg(save);
}

// --- Print statement ---

void Compiler::compilePrintStmt(PrintStmt* stmt) {
    int save = current_->free_reg;
    int func_reg = allocReg();

    // Use hoisted "print" if available (MOVE), otherwise GETGLOBAL
    bool found_hoisted = false;
    for (auto it = hoisted_globals_stack_.rbegin(); it != hoisted_globals_stack_.rend(); ++it) {
        for (const auto& e : it->entries) {
            if (e.name == "print") {
                emitABC(OP_MOVE, (uint8_t)func_reg, (uint8_t)e.reg, 0);
                found_hoisted = true;
                break;
            }
        }
        if (found_hoisted) break;
    }
    if (!found_hoisted) {
        emitGetGlobal(func_reg, "print");
    }

    int arg_reg = allocReg();
    compileExpr(stmt->expression, arg_reg);

    emitABC(OP_CALL, (uint8_t)func_reg, 2, 1); // 1 arg, 0 results
    setFreeReg(save);
}

// --- Var statement ---

void Compiler::compileVarStmt(VarStmt* stmt) {
    currentLine_ = stmt->name.line;
    const char* name = stmt->name.identifier;

    if (current_->scope_depth > 0) {
        // Local variable
        ValueType inferred = stmt->initializer ? inferExprType(stmt->initializer) : VAL_UNKNOWN;
        bool rhs_maybe_shared = stmt->initializer ? exprMayBeShared(stmt->initializer) : false;
        bool keep_plain = rhs_maybe_shared && type_prefers_plain_binding(inferred);
        bool maybe_shared = rhs_maybe_shared && !keep_plain;
        int reg = addLocal(name, maybe_shared);
        current_->locals.back().inferred_type = inferred;

        if (stmt->initializer) {
            if (keep_plain) {
                compileUnwrappedExpr(stmt->initializer, reg);
            } else {
                compileExpr(stmt->initializer, reg);
            }
        } else {
            emitABC(OP_LOADNIL, (uint8_t)reg, 0, 0);
        }
        if (stmt->is_annotated) {
            emitABC(OP_TYPECHECK, (uint8_t)reg, (uint8_t)stmt->type_hint, 0);
        }
        if (stmt->is_const) {
            emitABC(OP_FREEZE, (uint8_t)reg, 0, 0);
            current_->locals.back().is_const = true;
        }
        if (inferred == VAL_UNKNOWN && stmt->initializer) {
            emitABC(OP_TYPELOCK, (uint8_t)reg, 0, 0);
            current_->proto->has_type_locks = true;
        }

        // Local initializers may use temporary registers while evaluating the
        // RHS, but the binding itself must remain packed at its assigned
        // register so local index -> register mapping stays stable.
        setFreeReg(reg + 1);
    } else {
        // Global variable
        ValueType inferred = stmt->initializer ? inferExprType(stmt->initializer) : VAL_UNKNOWN;
        bool rhs_maybe_shared = stmt->initializer ? exprMayBeShared(stmt->initializer) : false;
        bool keep_plain = rhs_maybe_shared && type_prefers_plain_binding(inferred);
        bool maybe_shared = rhs_maybe_shared && !keep_plain;
        int save = current_->free_reg;
        int reg = allocReg();
        if (stmt->initializer) {
            if (keep_plain) {
                compileUnwrappedExpr(stmt->initializer, reg);
            } else {
                compileExpr(stmt->initializer, reg);
            }
        } else {
            emitABC(OP_LOADNIL, (uint8_t)reg, 0, 0);
        }
        if (stmt->is_annotated) {
            emitABC(OP_TYPECHECK, (uint8_t)reg, (uint8_t)stmt->type_hint, 0);
            // stmt->type_hint is a NumberType, NOT a ValueType — the raw
            // cast recorded e.g. NUM_INT64(1) as VAL_BOOL(1) in
            // global_types_, which the assignment lock check then trips on.
            switch ((NumberType)stmt->type_hint) {
                case NUM_INT64:   inferred = VAL_INT64;   break;
                case NUM_UINT64:  inferred = VAL_UINT64;  break;
                case NUM_FLOAT64: inferred = VAL_FLOAT64; break;
                default:          inferred = VAL_UNKNOWN; break;
            }
        }
        if (stmt->is_const) emitABC(OP_FREEZE, (uint8_t)reg, 0, 0);
        emitSetGlobal(reg, name);
        if (stmt->is_const) {
            // Read-only like functions: reassignment fails at runtime too, and
            // spawned fibers may use it.
            const_globals_.insert(name);
            // A literal value is inlined into later uses: `i < LIMIT`
            // compiles like `i < 100` (no global load, constant folding,
            // immediate compares, the integer for-loop fast path).
            Value cv;
            if (constantValueOf(stmt->initializer, &cv) &&
                (cv.type == VAL_NIL || cv.type == VAL_BOOL || cv.type == VAL_INT64 ||
                 cv.type == VAL_FLOAT64 || cv.type == VAL_STRING)) {
                const_values_[name] = cv;
                global_types_[name] = cv.type;
            }
            int slot = state_ ? state_->assignGlobalSlot(name, globals_) : -1;
            if (slot >= 0) emitABx(OP_GLOBAL_READONLY, 2, (uint16_t)slot);   // constant
        }
        if (inferred != VAL_UNKNOWN) {
            global_types_[name] = inferred;
        }
        if (maybe_shared) {
            global_maybe_shared_[name] = true;
        }
        setFreeReg(save);
    }
}

// --- Block statement ---

void Compiler::compileBlockStmt(BlockStmt* stmt) {
    beginScope();
    bool saved_unreachable = unreachable_;
    unreachable_ = false;
    compileBlock(stmt->statements, stmt->count);
    bool block_unreachable = unreachable_;
    unreachable_ = saved_unreachable || block_unreachable;
    endScope();
}

// --- Condition compilation (fused compare+branch) ---
// When a condition is a comparison, emit OP_LT/LE/EQ directly followed by
// OP_JMP, skipping the 4-instruction LOADBOOL+TEST pattern.
// Returns the jump index to patch (jumps when condition is FALSE).

// Branch-context lowering for compound conditions. Appends to `false_jumps`
// every emitted jump that is taken when the condition is FALSE; jumps taken on
// a short-circuit TRUE are patched internally to the end of the condition
// sequence (i.e. into the then-branch). This lets `if (a < b && c < d)` compile
// to two fused compare+branch pairs instead of materializing booleans through
// cmp + JMP + LOADBOOL x2 + TEST per operand (~10 instructions down to 4).
void Compiler::compileConditionJumps(Expr* cond, std::vector<int>& false_jumps) {
    while (cond->type == EXPR_GROUPING) cond = cond->as.grouping.expression;

    Value cond_const;
    if (constantValueOf(cond, &cond_const)) {
        // Constant condition: `while (true)` (or `if (DEBUG)` with a const
        // DEBUG) emits no test.
        if (!is_truthy(cond_const))
            false_jumps.push_back(emitJump());
        return;
    }

    if (cond->type == EXPR_UNARY &&
        (cond->as.unary.op.type == TOKEN_BANG || cond->as.unary.op.type == TOKEN_NOT)) {
        // !x : else when x is true. Emit x's false-jumps over an
        // unconditional jump-to-else; x-false lands after it (condition true).
        std::vector<int> inner_false;
        compileConditionJumps(cond->as.unary.right, inner_false);
        false_jumps.push_back(emitJump());
        for (int j : inner_false) patchJump(j);
        return;
    }

    if (cond->type == EXPR_BINARY) {
        TokenType op = cond->as.binary.op.type;
        if (op == TOKEN_AND || op == TOKEN_AND_AND) {
            compileConditionJumps(cond->as.binary.left, false_jumps);
            compileConditionJumps(cond->as.binary.right, false_jumps);
            return;
        }
        if (op == TOKEN_OR || op == TOKEN_OR_OR) {
            std::vector<int> left_false;
            compileConditionJumps(cond->as.binary.left, left_false);
            int jmp_true = emitJump();               // left true: skip the right test
            for (int j : left_false) patchJump(j);   // left false: evaluate right
            compileConditionJumps(cond->as.binary.right, false_jumps);
            patchJump(jmp_true);                     // lands at end of condition
            return;
        }
    }

    false_jumps.push_back(compileConditionJump(cond));
}

int Compiler::compileConditionJump(Expr* condition) {
    if (condition->type == EXPR_BINARY) {
        BinaryExpr* bin = &condition->as.binary;
        TokenType op = bin->op.type;

        if (op == TOKEN_LESS || op == TOKEN_LESS_EQUAL ||
            op == TOKEN_GREATER || op == TOKEN_GREATER_EQUAL ||
            op == TOKEN_EQUAL_EQUAL || op == TOKEN_BANG_EQUAL) {

            currentLine_ = bin->op.line;

            bool left_maybe_shared = exprMayBeShared(bin->left);
            bool right_maybe_shared = exprMayBeShared(bin->right);

            // Try compare-with-immediate: RHS is an integer literal in sBx range
            Value rimm;
            // Only for a provably numeric operand: the immediate compares
            // have no fallback to metamethods (`t < 5` on a table with __lt
            // raised "LTI requires numeric operand").
            if (type_is_numeric(inferExprType(bin->left)) &&
                constantValueOf(bin->right, &rimm) && rimm.type == VAL_INT64) {
                int64_t iv = rimm.as.i64;
                if (iv >= -SBX16_BIAS && iv <= SBX16_BIAS) {
                    int save = current_->free_reg;
                    int left = compileUnwrappedExpr(bin->left);
                    int imm = (int)iv;

                    switch (op) {
                        case TOKEN_LESS:
                            emitAsBx(OP_LTI, (uint8_t)left, imm); break;
                        case TOKEN_LESS_EQUAL:
                            emitAsBx(OP_LEI, (uint8_t)left, imm); break;
                        case TOKEN_GREATER:
                            emitAsBx(OP_GTI, (uint8_t)left, imm); break;
                        case TOKEN_GREATER_EQUAL:
                            emitAsBx(OP_GEI, (uint8_t)left, imm); break;
                        case TOKEN_EQUAL_EQUAL:
                            emitAsBx(OP_EQI, (uint8_t)left, imm); break;
                        case TOKEN_BANG_EQUAL:
                            emitAsBx(OP_NEI, (uint8_t)left, imm); break;
                        default: break;
                    }

                    int jmp = emitJump();
                    setFreeReg(save);
                    return jmp;
                }
            }

            // Try compare-with-immediate: LHS is an integer literal in sBx range (swap operands)
            Value limm;
            if (type_is_numeric(inferExprType(bin->right)) &&
                constantValueOf(bin->left, &limm) && limm.type == VAL_INT64) {
                int64_t iv = limm.as.i64;
                if (iv >= -SBX16_BIAS && iv <= SBX16_BIAS) {
                    int save = current_->free_reg;
                    int right = compileUnwrappedExpr(bin->right);
                    int imm = (int)iv;

                    // Swap: (imm < R) == (R > imm), etc.
                    switch (op) {
                        case TOKEN_LESS:
                            emitAsBx(OP_GTI, (uint8_t)right, imm); break;
                        case TOKEN_LESS_EQUAL:
                            emitAsBx(OP_GEI, (uint8_t)right, imm); break;
                        case TOKEN_GREATER:
                            emitAsBx(OP_LTI, (uint8_t)right, imm); break;
                        case TOKEN_GREATER_EQUAL:
                            emitAsBx(OP_LEI, (uint8_t)right, imm); break;
                        case TOKEN_EQUAL_EQUAL:
                            emitAsBx(OP_EQI, (uint8_t)right, imm); break;
                        case TOKEN_BANG_EQUAL:
                            emitAsBx(OP_NEI, (uint8_t)right, imm); break;
                        default: break;
                    }

                    int jmp = emitJump();
                    setFreeReg(save);
                    return jmp;
                }
            }

            // General compare path — use RK encoding when possible
            int save = current_->free_reg;
            uint8_t rk_left, rk_right;
            if (!left_maybe_shared && tryExprAsRK(bin->left, &rk_left)) {
            } else {
                int left = compileUnwrappedExpr(bin->left);
                rk_left = (uint8_t)left;
            }
            if (!right_maybe_shared && tryExprAsRK(bin->right, &rk_right)) {
            } else {
                int right = compileUnwrappedExpr(bin->right);
                rk_right = (uint8_t)right;
            }

            ValueType lt = inferExprType(bin->left);
            ValueType rt = inferExprType(bin->right);
            bool ii = (lt == VAL_INT64 && rt == VAL_INT64);
            bool ff = (lt == VAL_FLOAT64 && rt == VAL_FLOAT64);

            switch (op) {
                case TOKEN_LESS:
                    emitABC(ii ? OP_LT_II : ff ? OP_LT_FF : OP_LT, 0, rk_left, rk_right); break;
                case TOKEN_LESS_EQUAL:
                    emitABC(ii ? OP_LE_II : ff ? OP_LE_FF : OP_LE, 0, rk_left, rk_right); break;
                case TOKEN_GREATER:
                    emitABC(ii ? OP_LT_II : ff ? OP_LT_FF : OP_LT, 0, rk_right, rk_left); break;
                case TOKEN_GREATER_EQUAL:
                    emitABC(ii ? OP_LE_II : ff ? OP_LE_FF : OP_LE, 0, rk_right, rk_left); break;
                case TOKEN_EQUAL_EQUAL:
                    emitABC(ii ? OP_EQ_II : ff ? OP_EQ_FF : OP_EQ, 0, rk_left, rk_right); break;
                case TOKEN_BANG_EQUAL:
                    emitABC(ii ? OP_EQ_II : ff ? OP_EQ_FF : OP_EQ, 1, rk_left, rk_right); break;
                default: break;
            }

            int jmp = emitJump();
            setFreeReg(save);
            return jmp;
        }
    }

    // Fallback: compile expression to a register, then TESTJMP
    int save = current_->free_reg;
    int cond_reg = compileExpr(condition);
    int jmp = current_->proto->currentPC();
    emitAsBx(OP_TESTJMP, (uint8_t)cond_reg, 0);  // patched later
    setFreeReg(save);
    return jmp;
}

// --- If statement ---

void Compiler::compileIfStmt(IfStmt* stmt) {
    currentLine_ = 0;

    std::vector<int> else_jumps;
    compileConditionJumps(stmt->condition, else_jumps);

    // Then branch
    unreachable_ = false;
    compileStmt(stmt->then_branch);
    bool then_unreachable = unreachable_;

    if (stmt->else_branch) {
        unreachable_ = false;
        int jmp_end = emitJump();
        for (int j : else_jumps) patchJump(j);
        compileStmt(stmt->else_branch);
        bool else_unreachable = unreachable_;
        patchJump(jmp_end);
        unreachable_ = then_unreachable && else_unreachable;
    } else {
        for (int j : else_jumps) patchJump(j);
        unreachable_ = false;
    }
}

// --- While statement ---

void Compiler::compileWhileStmt(WhileStmt* stmt) {
    // Scope the hoisted-global registers to this loop (the for-loop paths do
    // the same); otherwise each sequential while leaks its hoist registers
    // until function end, inflating num_registers.
    beginScope();
    int hoisted = hoistLoopGlobals(stmt->body);

    LoopContext loop;
    loop.start_pc = current_->proto->currentPC();
    loop.is_for_loop = false;
    loop.scope_depth = current_->scope_depth;
    loop.open_trys_at_entry = current_->open_trys;
    current_->loops.push_back(loop);

    std::vector<int> exit_jumps;
    compileConditionJumps(stmt->condition, exit_jumps);

    unreachable_ = false;
    compileStmt(stmt->body);

    // Jump back to condition
    if (!unreachable_) {
        int loop_start = current_->loops.back().start_pc;
        int offset = loop_start - (current_->proto->currentPC() + 1);
        current_->proto->emitJump(offset, currentLine_);
    }

    for (int j : exit_jumps) patchJump(j);

    // Patch break jumps
    for (int jmp : current_->loops.back().break_jumps) {
        patchJump(jmp);
    }
    current_->loops.pop_back();

    if (hoisted > 0) hoisted_globals_stack_.pop_back();
    endScope();
    unreachable_ = false;
}

// --- For statement ---

// Detect if a for-statement matches the numeric for-loop pattern:
//   for (var <name> = <start>; <name> < <limit>; <name> = <name> + <step>)
// Returns true if the pattern is matched and sets the output parameters.
static bool isNumericForLoop(ForStmt* stmt, const char** var_name,
                             Expr** start_expr, Expr** limit_expr,
                             int64_t* step_val, bool* count_up) {
    if (!stmt->initializer || !stmt->condition || !stmt->increment)
        return false;

    // Initializer must be a var statement
    if (stmt->initializer->type != STMT_VAR)
        return false;
    VarStmt* var = &stmt->initializer->as.var;
    if (!var->initializer)
        return false;
    *var_name = var->name.identifier;
    *start_expr = var->initializer;

    // Condition must be a binary comparison involving the loop variable
    if (stmt->condition->type != EXPR_BINARY)
        return false;
    BinaryExpr* cond = &stmt->condition->as.binary;
    TokenType cmp = cond->op.type;

    // <var> < limit  or  <var> <= limit  (counting up)
    if ((cmp == TOKEN_LESS || cmp == TOKEN_LESS_EQUAL) &&
        cond->left->type == EXPR_VARIABLE &&
        strcmp(cond->left->as.variable.name.identifier, *var_name) == 0) {
        *limit_expr = cond->right;
        *count_up = true;
    }
    // <var> > limit  or  <var> >= limit  (counting down)
    else if ((cmp == TOKEN_GREATER || cmp == TOKEN_GREATER_EQUAL) &&
             cond->left->type == EXPR_VARIABLE &&
             strcmp(cond->left->as.variable.name.identifier, *var_name) == 0) {
        *limit_expr = cond->right;
        *count_up = false;
    }
    else return false;

    // Increment: i = i + step, i = i - step, i++, or i--
    Expr* inc = stmt->increment;

    // Handle i++ / i--
    if (inc->type == EXPR_INCREMENT) {
        IncrementExpr* ie = &inc->as.increment;
        if (strcmp(ie->name.identifier, *var_name) != 0)
            return false;
        *step_val = ie->is_increment ? 1 : -1;
        return (*count_up == (*step_val > 0));
    }

    if (inc->type != EXPR_ASSIGNMENT)
        return false;
    AssignmentExpr* assign = &inc->as.assignment;

    // Target must be the loop variable
    if (assign->target->type != EXPR_VARIABLE ||
        strcmp(assign->target->as.variable.name.identifier, *var_name) != 0)
        return false;

    // Value must be <var> + <literal> or <var> - <literal>
    if (assign->value->type != EXPR_BINARY)
        return false;
    BinaryExpr* step_expr = &assign->value->as.binary;
    if (step_expr->op.type != TOKEN_PLUS && step_expr->op.type != TOKEN_MINUS)
        return false;

    // Left side of addition must be the loop var
    if (step_expr->left->type != EXPR_VARIABLE ||
        strcmp(step_expr->left->as.variable.name.identifier, *var_name) != 0)
        return false;

    // Right side must be an integer literal
    if (step_expr->right->type != EXPR_LITERAL ||
        step_expr->right->as.literal.value.type != VAL_INT64)
        return false;
    int64_t sv = step_expr->right->as.literal.value.as.i64;
    if (step_expr->op.type == TOKEN_MINUS) sv = -sv;
    if (sv == 0) return false;
    *step_val = sv;

    return (*count_up == (sv > 0));
}

// Whether a numeric for loop's limit has the same value on every iteration,
// so evaluating it once (as the IFOR fast path does) matches the general
// loop, which re-evaluates the condition each time: constants, and locals
// the body never assigns and no closure captures, combined with arithmetic.
// Calls (`size(a)`), globals and fields can change, so they don't qualify.
bool Compiler::loopLimitIsStable(Expr* e, const AstNameScan& body) {
    if (!e) return false;
    Value v;
    if (constantValueOf(e, &v)) return true;
    switch (e->type) {
        case EXPR_VARIABLE: {
            const char* name = e->as.variable.name.identifier;
            int local = resolveLocal(name);
            return local >= 0 && !current_->locals[local].is_captured &&
                   !body.assigned.count(name);
        }
        case EXPR_GROUPING:
            return loopLimitIsStable(e->as.grouping.expression, body);
        case EXPR_UNARY:
            return e->as.unary.op.type == TOKEN_MINUS &&
                   loopLimitIsStable(e->as.unary.right, body);
        case EXPR_BINARY: {
            TokenType op = e->as.binary.op.type;
            return (op == TOKEN_PLUS || op == TOKEN_MINUS || op == TOKEN_STAR ||
                    op == TOKEN_SLASH || op == TOKEN_PERCENT) &&
                   loopLimitIsStable(e->as.binary.left, body) &&
                   loopLimitIsStable(e->as.binary.right, body);
        }
        default:
            return false;
    }
}

void Compiler::compileForStmt(ForStmt* stmt) {
    // Try numeric for-loop optimization: FORPREP/FORLOOP
    const char* var_name = nullptr;
    Expr* start_expr = nullptr;
    Expr* limit_expr = nullptr;
    int64_t step_val = 0;
    bool count_up = true;

    // The IFOR fast path is only sound when start and limit are integers:
    // vm_op_iforprep/iforloop operate on raw i64 register contents, and the
    // `<` to `<= limit-1` rewrite is wrong for fractional limits. Gate on
    // statically-proven int64; anything else takes the generic loop below.
    //
    // It also keeps its own counter and evaluates the limit once, so it is
    // used only when that gives the same results as the general loop: the
    // body doesn't assign the loop variable or capture it in a closure (the
    // general loop has one variable that closures share), and the limit is
    // stable (loopLimitIsStable).
    bool numeric = isNumericForLoop(stmt, &var_name, &start_expr, &limit_expr,
                                    &step_val, &count_up) &&
                   inferExprType(start_expr) == VAL_INT64 &&
                   inferExprType(limit_expr) == VAL_INT64;
    if (numeric) {
        AstNameScan body_scan;
        body_scan.stmt(stmt->body);
        numeric = !body_scan.assigned.count(var_name) &&
                  !body_scan.used_in_closures.count(var_name) &&
                  loopLimitIsStable(limit_expr, body_scan);
    }
    if (numeric) {
        beginScope();

        int hoisted = hoistLoopGlobals(stmt->body);

        // Reserve 4 consecutive registers: index, limit, step, loop_var
        // Use addLocal with internal names for the 3 hidden registers so the
        // locals vector stays in sync with register indices.
        int base = current_->free_reg;
        addLocal("(for index)");
        current_->locals.back().inferred_type = VAL_INT64;
        addLocal("(for limit)");
        current_->locals.back().inferred_type = VAL_INT64;
        addLocal("(for step)");
        current_->locals.back().inferred_type = VAL_INT64;
        addLocal(var_name);
        current_->locals.back().inferred_type = VAL_INT64;
        int idx_reg = base;
        int limit_reg = base + 1;
        int step_reg = base + 2;

        // Compile start and limit values
        compileExpr(start_expr, idx_reg);
        compileExpr(limit_expr, limit_reg);

        // For <= comparisons, FORLOOP uses <=, which is what we want.
        // For < comparisons, adjust limit: limit = limit - 1 (integer only).
        // First test the real condition once: if `start < limit` fails the
        // loop runs zero times, and when it holds, limit - 1 cannot wrap.
        // Without this guard `i < INT64_MIN` became `i <= INT64_MAX`, which
        // looped (practically) forever.
        BinaryExpr* cond = &stmt->condition->as.binary;
        int skip_loop_jump = -1;
        if (count_up && cond->op.type == TOKEN_LESS) {
            emitABC(OP_LT, 0, (uint8_t)idx_reg, (uint8_t)limit_reg);
            skip_loop_jump = emitJump();
            emitAsBx(OP_SUBI, (uint8_t)limit_reg, 1);
        } else if (!count_up && cond->op.type == TOKEN_GREATER) {
            emitABC(OP_LT, 0, (uint8_t)limit_reg, (uint8_t)idx_reg);
            skip_loop_jump = emitJump();
            emitAsBx(OP_ADDI, (uint8_t)limit_reg, 1);
        }

        // Load step
        if (step_val >= -SBX16_BIAS && step_val <= SBX16_BIAS) {
            emitAsBx(OP_LOADINT, (uint8_t)step_reg, (int)step_val);
        } else {
            int ki = current_->proto->addIntConstant(step_val);
            emitLoadK(step_reg, ki);
        }

        // Use integer-specialized IFORPREP/IFORLOOP since the step
        // is always an integer literal (guaranteed by isNumericForLoop).
        int forprep_pc = current_->proto->currentPC();
        emitAsBx(OP_IFORPREP, (uint8_t)base, 0);  // patch later

        LoopContext loop;
        loop.start_pc = current_->proto->currentPC();
        loop.is_for_loop = true;
        loop.scope_depth = current_->scope_depth;
        loop.open_trys_at_entry = current_->open_trys;
    current_->loops.push_back(loop);

        // Body
        unreachable_ = false;
        compileStmt(stmt->body);

        // Patch continue jumps to IFORLOOP
        for (int jmp : current_->loops.back().continue_jumps) {
            patchJump(jmp);
        }

        int forloop_pc = current_->proto->currentPC();
        int body_start = loop.start_pc;
        int back_offset = body_start - (forloop_pc + 1);
        emitAsBx(OP_IFORLOOP, (uint8_t)base, back_offset);

        // Patch FORPREP to jump to FORLOOP
        current_->proto->patchJump(forprep_pc, forloop_pc);

        // Patch break jumps to after FORLOOP
        for (int jmp : current_->loops.back().break_jumps) {
            patchJump(jmp);
        }
        if (skip_loop_jump >= 0) patchJump(skip_loop_jump);
        current_->loops.pop_back();
        if (hoisted > 0) hoisted_globals_stack_.pop_back();
        endScope();
        unreachable_ = false;
        return;
    }

    // General for-loop (non-numeric pattern)
    beginScope();

    // Initializer
    if (stmt->initializer) {
        compileStmt(stmt->initializer);
    }

    int hoisted = hoistLoopGlobals(stmt->body);

    LoopContext loop;
    loop.start_pc = current_->proto->currentPC();
    loop.is_for_loop = true;
    loop.scope_depth = current_->scope_depth;
    loop.open_trys_at_entry = current_->open_trys;
    current_->loops.push_back(loop);

    std::vector<int> exit_jumps;

    // Condition
    if (stmt->condition) {
        compileConditionJumps(stmt->condition, exit_jumps);
    }

    // Body
    unreachable_ = false;
    compileStmt(stmt->body);

    // Patch continue jumps to here (the increment step)
    for (int jmp : current_->loops.back().continue_jumps) {
        patchJump(jmp);
    }

    unreachable_ = false;
    if (stmt->increment) {
        int save = current_->free_reg;
        compileExpr(stmt->increment);
        setFreeReg(save);
    }

    // Jump back to condition
    int loop_start = current_->loops.back().start_pc;
    int offset = loop_start - (current_->proto->currentPC() + 1);
    current_->proto->emitJump(offset, currentLine_);

    for (int j : exit_jumps) patchJump(j);

    // Patch break jumps
    for (int jmp : current_->loops.back().break_jumps) {
        patchJump(jmp);
    }
    current_->loops.pop_back();
    if (hoisted > 0) hoisted_globals_stack_.pop_back();
    endScope();
    unreachable_ = false;
}

// --- Function statement ---

void Compiler::compileFunctionStmt(FunctionStmt* stmt) {
    currentLine_ = stmt->name.line;
    const char* name = stmt->name.identifier;

    bool saved_unreachable = unreachable_;
    unreachable_ = false;
    FunctionState* enclosing = current_;
    FunctionState child_fs;
    // Hoisted globals live in the enclosing function's registers; the
    // child must not resolve names to them (a closure in a loop that
    // called a hoisted global function read its own register instead).
    std::vector<HoistedGlobals> enclosing_hoisted;
    enclosing_hoisted.swap(hoisted_globals_stack_);
    child_fs.proto = new Prototype();
    child_fs.proto->globals = globals_;
    child_fs.proto->name = name ? name : "";
    if (!enclosing->proto->source.empty())
        child_fs.proto->source = enclosing->proto->source;
    child_fs.enclosing = enclosing;
    child_fs.scope_depth = 0;
    child_fs.free_reg = 0;
    child_fs.max_reg = 0;

    if (stmt->return_type != VAL_UNKNOWN)
        child_fs.proto->return_type = stmt->return_type;

    current_ = &child_fs;

    beginScope();

    child_fs.proto->num_params = (int)stmt->param_count;
    child_fs.proto->param_unwrap_on_entry.assign(stmt->param_count, 0);
    std::vector<bool> param_needs_identity =
        compute_param_shared_identity_flags(stmt->params, stmt->param_count,
                                            stmt->param_types,
                                            stmt->body, stmt->body_count,
                                            child_fs.proto->return_type);
    bool any_annotated_param = false;
    for (size_t i = 0; i < stmt->param_count; i++) {
        bool maybe_shared = param_needs_identity[i];
        addLocal(stmt->params[i].identifier, maybe_shared);
        if (stmt->param_types && stmt->param_types[i] != VAL_UNKNOWN) {
            current_->locals.back().inferred_type = stmt->param_types[i];
            any_annotated_param = true;
        }
        child_fs.proto->param_unwrap_on_entry[i] = maybe_shared ? 0 : 1;
    }
    if (any_annotated_param) {
        child_fs.proto->param_type_hints.assign(stmt->param_count, (int8_t)VAL_UNKNOWN);
        for (size_t i = 0; i < stmt->param_count; i++)
            child_fs.proto->param_type_hints[i] = (int8_t)stmt->param_types[i];
    }
    child_fs.proto->min_params = emitParamDefaults(stmt->param_defaults, stmt->param_count);

    // Compile function body
    compileBlock(stmt->body, stmt->body_count);

    // Implicit return at end
    emitReturn(0, 0);

    endScope();

    // Finalize child prototype
    Prototype* child_proto = child_fs.proto;
    child_proto->num_registers = child_fs.max_reg;
    // Function bodies get the same superinstruction fusions as the top-level
    // chunk (only endCompiler ran the peephole before, so no function body
    // was ever optimized — the hottest code in any program).
    peepholeOptimize(child_proto);

    // Restore enclosing state
    current_ = enclosing;
    unreachable_ = saved_unreachable;
    hoisted_globals_stack_.swap(enclosing_hoisted);

    // Add child prototype to parent and emit CLOSURE
    int proto_idx = (int)current_->proto->protos.size();
    current_->proto->protos.push_back(child_proto);

    if (current_->scope_depth > 0) {
        int reg = addLocal(name);
        current_->locals.back().inferred_type = VAL_FUNCTION;
        emitABx(OP_CLOSURE, (uint8_t)reg, (uint16_t)proto_idx);
    } else {
        int save = current_->free_reg;
        int reg = allocReg();
        emitABx(OP_CLOSURE, (uint8_t)reg, (uint16_t)proto_idx);
        emitSetGlobal(reg, name);
        if (state_ && override_mode_ == MOBIUS_OVERRIDE_ERROR) {
            int slot = state_->assignGlobalSlot(name, globals_);
            if (slot < 0) {
                had_error_ = true;
            } else {
                emitABx(OP_GLOBAL_READONLY, 1, (uint16_t)slot);
                readonly_function_globals_.insert(name);
                // Record the prototype so calls to this global from inside other
                // functions can dispatch directly (see resolveDirectCallTarget).
                // Only closure-free functions qualify; a global function has no
                // enclosing locals to capture, but guard anyway.
                if (child_proto->upvalues.empty())
                    readonly_function_protos_[name] = child_proto;
            }
        }
        // Permissive chunks (override_behavior warn/quiet) skip the read-only
        // marking AND the direct-call binding: their functions stay
        // overridable, and every call goes through the global slot so an
        // override takes effect everywhere. The cost is confined to the
        // chunk that opted in.
        global_types_[name] = VAL_FUNCTION;
        setFreeReg(save);
    }
}

// --- Return statement ---

void Compiler::compileReturnStmt(ReturnStmt* stmt) {
    currentLine_ = stmt->keyword.line;

    if (stmt->value) {
        ValueType ret_t = inferExprType(stmt->value);
        if (exprMayBeShared(stmt->value)) {
            current_->proto->return_maybe_shared = true;
        }
        if (ret_t != VAL_UNKNOWN) {
            if (current_->proto->return_type == VAL_UNKNOWN) {
                current_->proto->return_type = ret_t;
            } else if (current_->proto->return_type != ret_t && ret_t != VAL_NIL) {
                compile_diag("Compile error [%s:%d]: function has inconsistent return "
                        "types: expected %s, got %s\n",
                        current_->proto->source.c_str(), currentLine_,
                        value_type_name(current_->proto->return_type),
                        value_type_name(ret_t));
                had_error_ = true;
            }
        }

        // Tail call optimization: if the return value is a direct call,
        // emit OP_TAILCALL instead of OP_CALL + OP_RETURN. Not inside a try:
        // a tail call replaces the frame, which would leave the handler's
        // catch_ip pointing into the replaced function's code. Fall through
        // to the plain call + TRY_END + RETURN path instead.
        if (stmt->value->type == EXPR_CALL && current_->open_trys == 0 &&
            current_->finallys.empty()) {
            compileTailCall(&stmt->value->as.call);
            return;
        }

        int save = current_->free_reg;
        int reg = compileExpr(stmt->value);
        if (!current_->finallys.empty()) {
            // The value is fixed before finally runs: copy it out of a
            // local's register so a finally body that assigns the local
            // doesn't change what is returned.
            int tmp = allocReg();
            emitABC(OP_MOVE, (uint8_t)tmp, (uint8_t)reg, 0);
            reg = tmp;
        }
        // The return expression is evaluated with the handlers still armed
        // (so `try { return risky() } catch ...` catches); pop them only on
        // the way out, running finally bodies.
        emitFinallyExits(0);
        if (!unreachable_) emitReturn(reg, 1);
        setFreeReg(save);
    } else {
        emitFinallyExits(0);
        if (!unreachable_) emitReturn(0, 0);
    }
}

// --- Switch statement ---

void Compiler::compileSwitchStmt(SwitchStmt* stmt) {
    // The subject gets its own scope. A plain local subject is used in place;
    // anything else is stored in a hidden local. A bare temporary would sit
    // in the register the first `var` of a case body claims (locals map
    // 1:1 onto registers), so that var would read back the subject.
    beginScope();
    int save = current_->free_reg;
    int disc_reg = -1;
    Expr* disc = stmt->discriminant;
    if (disc && disc->type == EXPR_VARIABLE &&
        resolveLocal(disc->as.variable.name.identifier) >= 0) {
        disc_reg = compileExpr(disc);
    } else {
        disc_reg = addLocal("(switch subject)");
        int value_reg = compileExpr(disc, disc_reg);
        if (value_reg != disc_reg) {
            emitABC(OP_MOVE, (uint8_t)disc_reg, (uint8_t)value_reg, 0);
        }
        setFreeReg(disc_reg + 1);
    }

    // Push a pseudo-loop so 'break' statements inside case bodies
    // can target the end of the switch (same semantics as C switch).
    LoopContext switch_loop;
    switch_loop.start_pc = current_->proto->currentPC();
    switch_loop.is_for_loop = false;
    switch_loop.is_switch = true;
    switch_loop.scope_depth = current_->scope_depth;
    switch_loop.open_trys_at_entry = current_->open_trys;
    current_->loops.push_back(switch_loop);

    std::vector<int> break_jumps;

    for (size_t i = 0; i < stmt->case_count; i++) {
        SwitchCase* sc = stmt->cases[i];

        // Multi-pattern OR-chain: if ANY pattern matches, jump to body.
        // For each pattern, emit a match check; on match, jump to body.
        // After all patterns, emit unconditional jump to no-match.
        std::vector<int> match_jumps;
        int final_no_match_jump = -1;
        bool has_destructure = false;
        CasePattern* destructure_pat = nullptr;

        for (size_t p = 0; p < sc->pattern_count; p++) {
            CasePattern* pat = sc->patterns[p];
            if (!pat) continue;

            switch (pat->type) {
                case PATTERN_VALUE: {
                    int ki = current_->proto->addConstant(pat->as.literal);
                    emitABC(OP_EQ, 1, (uint8_t)disc_reg, makeRK(ki));
                    match_jumps.push_back(emitJump());
                    break;
                }
                case PATTERN_EXPRESSION: {
                    int save2 = current_->free_reg;
                    int expr_reg = compileExpr(pat->as.expr_pattern.expression);
                    TokenType op = pat->as.expr_pattern.op;

                    bool is_relational = (op == TOKEN_LESS || op == TOKEN_LESS_EQUAL ||
                                          op == TOKEN_GREATER || op == TOKEN_GREATER_EQUAL);

                    if (is_relational) {
                        // If types are incompatible, skip this pattern (not an error in multi-pattern)
                        emitABC(OP_TYPECOMPAT, 1, (uint8_t)disc_reg, (uint8_t)expr_reg);
                        int compat_jump = emitJump();

                        // Types not compatible — skip to next pattern
                        int skip_pattern = emitJump();

                        patchJump(compat_jump);

                        switch (op) {
                            case TOKEN_LESS:
                                emitABC(OP_LT, 1, (uint8_t)disc_reg, (uint8_t)expr_reg); break;
                            case TOKEN_LESS_EQUAL:
                                emitABC(OP_LE, 1, (uint8_t)disc_reg, (uint8_t)expr_reg); break;
                            case TOKEN_GREATER:
                                emitABC(OP_LT, 1, (uint8_t)expr_reg, (uint8_t)disc_reg); break;
                            case TOKEN_GREATER_EQUAL:
                                emitABC(OP_LE, 1, (uint8_t)expr_reg, (uint8_t)disc_reg); break;
                            default: break;
                        }
                        match_jumps.push_back(emitJump());
                        patchJump(skip_pattern);
                    } else {
                        switch (op) {
                            case TOKEN_EQUAL_EQUAL:
                                emitABC(OP_EQ, 1, (uint8_t)disc_reg, (uint8_t)expr_reg); break;
                            case TOKEN_BANG_EQUAL:
                                emitABC(OP_EQ, 0, (uint8_t)disc_reg, (uint8_t)expr_reg); break;
                            default:
                                emitABC(OP_EQ, 1, (uint8_t)disc_reg, (uint8_t)expr_reg); break;
                        }
                        match_jumps.push_back(emitJump());
                    }
                    setFreeReg(save2);
                    break;
                }
                case PATTERN_RANGE: {
                    int save2 = current_->free_reg;
                    int start_reg = compileExpr(pat->as.range_pattern.start);
                    int end_reg = compileExpr(pat->as.range_pattern.end);

                    // Guard: types must be compatible
                    emitABC(OP_TYPECOMPAT, 1, (uint8_t)disc_reg, (uint8_t)start_reg);
                    int compat_jump = emitJump();
                    int skip_range = emitJump();
                    patchJump(compat_jump);

                    // start <= disc
                    emitABC(OP_LE, 1, (uint8_t)start_reg, (uint8_t)disc_reg);
                    int lower_ok = emitJump();
                    int lower_fail = emitJump();
                    patchJump(lower_ok);

                    // disc <= end (inclusive) or disc < end (exclusive)
                    if (pat->as.range_pattern.inclusive) {
                        emitABC(OP_LE, 1, (uint8_t)disc_reg, (uint8_t)end_reg);
                    } else {
                        emitABC(OP_LT, 1, (uint8_t)disc_reg, (uint8_t)end_reg);
                    }
                    match_jumps.push_back(emitJump());

                    patchJump(skip_range);
                    patchJump(lower_fail);
                    setFreeReg(save2);
                    break;
                }
                case PATTERN_ARRAY: {
                    int save2 = current_->free_reg;

                    // Type check: disc must be VAL_ARRAY
                    emitABC(OP_TYPEIS, 1, (uint8_t)disc_reg, (uint8_t)VAL_ARRAY);
                    int type_ok = emitJump();
                    int type_fail = emitJump();
                    patchJump(type_ok);

                    size_t elem_count = pat->as.array_pattern.element_count;
                    bool has_rest = pat->as.array_pattern.has_rest;

                    // Length check
                    int len_reg = allocReg();
                    emitABC(OP_LEN, (uint8_t)len_reg, (uint8_t)disc_reg, 0);
                    int expected_ki = current_->proto->addConstant(
                        make_int64_value((int64_t)elem_count));

                    if (has_rest) {
                        // length >= elem_count
                        emitABC(OP_LE, 1, makeRK(expected_ki), (uint8_t)len_reg);
                    } else {
                        // length == elem_count
                        emitABC(OP_EQ, 1, (uint8_t)len_reg, makeRK(expected_ki));
                    }
                    match_jumps.push_back(emitJump());
                    patchJump(type_fail);

                    setFreeReg(save2);
                    has_destructure = true;
                    destructure_pat = pat;
                    break;
                }

                case PATTERN_TABLE: {
                    // Type check: disc must be VAL_TABLE
                    emitABC(OP_TYPEIS, 1, (uint8_t)disc_reg, (uint8_t)VAL_TABLE);
                    int ttype_ok = emitJump();
                    int ttype_fail = emitJump();
                    patchJump(ttype_ok);

                    size_t field_count = pat->as.table_pattern.field_count;

                    // For required fields, check each is non-nil
                    int save2 = current_->free_reg;
                    std::vector<int> field_fail_jumps;
                    for (size_t f = 0; f < field_count; f++) {
                        if (pat->as.table_pattern.fields[f].is_optional) continue;
                        const char* key = pat->as.table_pattern.fields[f].key;
                        int field_reg = allocReg();
                        int key_ki = stringConstant(key);
                        emitABC(OP_INDEX_GET, (uint8_t)field_reg,
                                (uint8_t)disc_reg, makeRK(key_ki));
                        // Check field_reg is not nil (VAL_NIL == 0)
                        emitABC(OP_TYPEIS, 0, (uint8_t)field_reg, (uint8_t)VAL_NIL);
                        int not_nil = emitJump();
                        field_fail_jumps.push_back(emitJump());
                        patchJump(not_nil);
                    }
                    match_jumps.push_back(emitJump());

                    patchJump(ttype_fail);
                    for (int fj : field_fail_jumps) {
                        patchJump(fj);
                    }
                    setFreeReg(save2);
                    has_destructure = true;
                    destructure_pat = pat;
                    break;
                }

                case PATTERN_TYPE: {
                    emitABC(OP_TYPEIS, 1, (uint8_t)disc_reg,
                            (uint8_t)pat->as.type_pattern.value_type);
                    match_jumps.push_back(emitJump());
                    break;
                }

                case PATTERN_WILDCARD:
                    match_jumps.push_back(emitJump());
                    break;
                default:
                    break;
            }
        }

        // After all patterns: if we fall through, no pattern matched
        if (sc->pattern_count > 0 && !(sc->pattern_count == 1 &&
            sc->patterns[0] && sc->patterns[0]->type == PATTERN_WILDCARD)) {
            final_no_match_jump = emitJump();
        }

        // All match jumps land here (at the body)
        for (int jmp : match_jumps) {
            patchJump(jmp);
        }

        int guard_fail_jump = -1;
        if (sc->guard) {
            int save2 = current_->free_reg;
            int guard_reg = compileExpr(sc->guard);
            emitABC(OP_TEST, (uint8_t)guard_reg, 0, 0);
            guard_fail_jump = emitJump();
            setFreeReg(save2);
        }

        // Case body
        beginScope();

        // Emit destructuring bindings inside the body scope
        if (has_destructure && destructure_pat) {
            if (destructure_pat->type == PATTERN_ARRAY) {
                size_t elem_count = destructure_pat->as.array_pattern.element_count;
                for (size_t k = 0; k < elem_count; k++) {
                    const char* name = destructure_pat->as.array_pattern.elements[k].name;
                    if (name) {
                        const char* interned_name = pool_->intern(name)->data;
                        int local_reg = addLocal(interned_name);
                        int idx_ki = current_->proto->addConstant(
                            make_int64_value((int64_t)k));
                        emitABC(OP_INDEX_GET, (uint8_t)local_reg,
                                (uint8_t)disc_reg, makeRK(idx_ki));
                    }
                }
                if (destructure_pat->as.array_pattern.has_rest &&
                    destructure_pat->as.array_pattern.rest_name) {
                    const char* rest_interned = pool_->intern(destructure_pat->as.array_pattern.rest_name)->data;
                    int rest_reg = addLocal(rest_interned);
                    int len_reg = allocReg();
                    emitABC(OP_LEN, (uint8_t)len_reg, (uint8_t)disc_reg, 0);

                    int capacity = (int)elem_count > 0 ? 8 : 0;
                    emitABC(OP_NEWARRAY, (uint8_t)rest_reg, (uint8_t)capacity, 0);

                    // Build rest array: for i = elem_count .. len-1
                    int idx_reg = allocReg();
                    int elem_reg = allocReg();
                    int start_ki = current_->proto->addConstant(
                        make_int64_value((int64_t)elem_count));
                    emitLoadK(idx_reg, start_ki);

                    // Simple loop: while idx_reg < len_reg
                    int loop_start = current_->proto->currentPC();
                    emitABC(OP_LT, 1, (uint8_t)idx_reg, (uint8_t)len_reg);
                    int loop_body = emitJump();
                    int loop_exit = emitJump();
                    patchJump(loop_body);

                    emitABC(OP_INDEX_GET, (uint8_t)elem_reg,
                            (uint8_t)disc_reg, (uint8_t)idx_reg);
                    // Push to rest array via native call
                    // Use SETTABLE with integer key: rest[idx - elem_count] = elem
                    int offset_ki = current_->proto->addConstant(
                        make_int64_value((int64_t)elem_count));
                    int offset_reg = allocReg();
                    emitABC(OP_SUB, (uint8_t)offset_reg,
                            (uint8_t)idx_reg, makeRK(offset_ki));
                    emitABC(OP_INDEX_SET, (uint8_t)rest_reg,
                            (uint8_t)offset_reg, (uint8_t)elem_reg);
                    emitABC(OP_INC, (uint8_t)idx_reg, (uint8_t)idx_reg, 0);
                    int back_offset = loop_start - (current_->proto->currentPC() + 1);
                    current_->proto->emitJump(back_offset, currentLine_);
                    patchJump(loop_exit);

                    setFreeReg(rest_reg + 1);
                }
            } else if (destructure_pat->type == PATTERN_TABLE) {
                size_t field_count = destructure_pat->as.table_pattern.field_count;
                for (size_t k = 0; k < field_count; k++) {
                    const char* key = destructure_pat->as.table_pattern.fields[k].key;
                    const char* bind = destructure_pat->as.table_pattern.fields[k].bind_name;
                    const char* var_name = bind ? bind : key;
                    const char* interned_var = pool_->intern(var_name)->data;
                    int local_reg = addLocal(interned_var);
                    int key_ki = stringConstant(key);
                    emitABC(OP_INDEX_GET, (uint8_t)local_reg,
                            (uint8_t)disc_reg, makeRK(key_ki));
                }
            }
        }

        unreachable_ = false;
        compileBlock(sc->body, sc->body_count);
        endScope();
        unreachable_ = false;

        if (sc->has_break) {
            break_jumps.push_back(emitJump());
        }

        if (guard_fail_jump >= 0) {
            patchJump(guard_fail_jump);
        }
        if (final_no_match_jump >= 0) {
            patchJump(final_no_match_jump);
        }
    }

    // Default case
    if (stmt->default_body && stmt->default_body_count > 0) {
        unreachable_ = false;
        beginScope();
        compileBlock(stmt->default_body, stmt->default_body_count);
        endScope();
    }

    // Patch all break jumps to here (from has_break on SwitchCase)
    for (int jmp : break_jumps) {
        patchJump(jmp);
    }

    // Patch break jumps from STMT_BREAK inside case bodies
    for (int jmp : current_->loops.back().break_jumps) {
        patchJump(jmp);
    }
    current_->loops.pop_back();

    endScope();
    setFreeReg(save);
    unreachable_ = false;
}

// --- Break ---

// Before break/continue jumps out of (or back through) a loop body, close
// any captured locals declared inside it. endScope emits these CLOSEs on
// the normal path, but the jump skips them, which left closures pointing
// at stack slots the loop or later code reused (they read garbage).
void Compiler::closeLoopLocals(const LoopContext& loop) {
    int first = -1;
    bool any_captured = false;
    for (int i = 0; i < (int)current_->locals.size(); i++) {
        if (current_->locals[i].depth > loop.scope_depth) {
            if (first < 0) first = i;
            if (current_->locals[i].is_captured) any_captured = true;
        }
    }
    if (first >= 0 && any_captured) emitABC(OP_CLOSE, (uint8_t)first, 0, 0);
}

void Compiler::compileBreakStmt() {
    if (current_->loops.empty()) {
        compile_diag("Compile error [%s:%d]: 'break' outside of loop\n",
                current_->proto->source.c_str(), currentLine_);
        had_error_ = true;
        return;
    }
    // Pop handlers for try regions entered inside the loop that this break
    // is jumping out of.
    emitFinallyExits(current_->loops.back().open_trys_at_entry);
    closeLoopLocals(current_->loops.back());
    int jmp = emitJump();
    current_->loops.back().break_jumps.push_back(jmp);
}

// --- Continue ---

void Compiler::compileContinueStmt() {
    // `continue` belongs to the nearest real loop. A switch pushes a
    // pseudo-loop so `break` can leave it, and continuing that pseudo-loop
    // jumped back to the switch's own pattern tests: an infinite loop.
    LoopContext* target = nullptr;
    for (auto it = current_->loops.rbegin(); it != current_->loops.rend(); ++it) {
        if (!it->is_switch) { target = &*it; break; }
    }
    if (!target) {
        compile_diag("Compile error [%s:%d]: 'continue' outside of loop\n",
                current_->proto->source.c_str(), currentLine_);
        had_error_ = true;
        return;
    }

    LoopContext& loop = *target;

    // Pop handlers for try regions entered inside the loop body; the next
    // iteration re-arms them via its own TRY_BEGIN.
    emitFinallyExits(loop.open_trys_at_entry);
    closeLoopLocals(loop);

    if (loop.is_for_loop) {
        // For loop: the increment hasn't been emitted yet.
        // Emit a forward jump and record it for patching.
        int jmp = emitJump();
        loop.continue_jumps.push_back(jmp);
    } else {
        // While loop: jump back to the condition
        int offset = loop.start_pc - (current_->proto->currentPC() + 1);
        current_->proto->emitJump(offset, currentLine_);
    }
}

// --- Import ---

void Compiler::compileImportStmt(ImportStmt* stmt) {
    currentLine_ = stmt->keyword.line;

    int save = current_->free_reg;

    const char* mod_name = stmt->module_name.literal.string;
    int mod_ki = stringConstant(mod_name);

    const char* target_name = nullptr;
    if (stmt->has_alias) {
        // Dotted paths (e.g. "math.trig") are stored as TOKEN_STRING in literal.string.
        // Simple identifiers (e.g. "m") are TOKEN_IDENTIFIER in .identifier.
        if (stmt->alias.type == TOKEN_STRING && stmt->alias.literal.string) {
            target_name = stmt->alias.literal.string;
        } else if (stmt->alias.identifier) {
            target_name = stmt->alias.identifier;
        }
    }
    if (!target_name) {
        target_name = mod_name;
    }
    int alias_ki = stringConstant(target_name);

    // Single self-contained instruction: the VM handles _GLOBAL spreading,
    // simple namespace creation, and dotted namespace creation internally.
    int scratch = allocReg();
    emitABC(OP_IMPORT, (uint8_t)scratch, makeRK(mod_ki), makeRK(alias_ki));

    setFreeReg(save);
}

// --- Enum ---

void Compiler::compileEnumStmt(EnumStmt* stmt) {
    currentLine_ = stmt->keyword.line;

    enum_names_.insert(stmt->name.identifier);

    int save = current_->free_reg;
    int enum_reg = allocReg();

    int name_ki = stringConstant(stmt->name.identifier);
    emitABx(OP_NEWENUM, (uint8_t)enum_reg, (uint16_t)name_ki);

    int idx = 0;
    for (EnumMemberDef* m = stmt->members; m; m = m->next, idx++) {
        int inner_save = current_->free_reg;
        int member_name_ki = stringConstant(m->name.identifier);

        if (m->value) {
            int val_reg = compileExpr(m->value);
            emitABC(OP_ENUMVAL, (uint8_t)enum_reg, (uint8_t)val_reg, makeRK(member_name_ki));
        } else {
            int val_reg = allocReg();
            emitAsBx(OP_LOADINT, (uint8_t)val_reg, idx);
            emitABC(OP_ENUMVAL, (uint8_t)enum_reg, (uint8_t)val_reg, makeRK(member_name_ki));
        }
        setFreeReg(inner_save);
    }

    emitSetGlobal(enum_reg, stmt->name.identifier);

    char enum_var[256];
    snprintf(enum_var, sizeof(enum_var), "__enum_%s", stmt->name.identifier);
    const char* interned = pool_->intern(enum_var)->data;
    emitSetGlobal(enum_reg, interned);

    setFreeReg(save);
}

void Compiler::compileStructTypeRefValue(const StructTypeRef& type, int dest) {
    if (type.is_builtin_type ||
        type.type_name.type == TOKEN_TYPE_INT64 ||
        type.type_name.type == TOKEN_TYPE_UINT64 ||
        type.type_name.type == TOKEN_TYPE_FLOAT64) {
        const char* type_name = type.type_name.identifier;
        switch (type.type_name.type) {
            case TOKEN_TYPE_INT64: type_name = "int64"; break;
            case TOKEN_TYPE_UINT64: type_name = "uint64"; break;
            case TOKEN_TYPE_FLOAT64: type_name = "float64"; break;
            default: break;
        }
        int ki = stringConstant(type_name);
        emitLoadK(dest, ki);
        return;
    }

    VariableExpr ref = {};
    ref.name = type.type_name;
    compileVariable(&ref, dest);
}

void Compiler::compileStructMembersArray(StructMemberDef* members, size_t count, int array_reg) {
    emitABC(OP_NEWARRAY, (uint8_t)array_reg, (uint8_t)(count & 0xFF), 0);

    for (size_t i = 0; i < count; i++) {
        int save = current_->free_reg;
        int member_reg = allocReg();
        emitABC(OP_NEWTABLE, (uint8_t)member_reg, 0, 4);

        auto set_field = [&](int table_reg, const char* key_name, int value_reg) {
            int key_ki = stringConstant(key_name);
            emitABC(OP_INDEX_SET, (uint8_t)table_reg, makeRK(key_ki), (uint8_t)value_reg);
        };

        int kind_reg = allocReg();
        const char* kind_name = "field";
        if (members[i].kind == STRUCT_MEMBER_UNION) kind_name = "union";
        else if (members[i].kind == STRUCT_MEMBER_STRUCT) kind_name = "struct";
        int kind_ki = stringConstant(kind_name);
        emitLoadK(kind_reg, kind_ki);
        set_field(member_reg, "kind", kind_reg);

        if (members[i].kind == STRUCT_MEMBER_FIELD) {
            const StructFieldDef& field = members[i].as.field;

            int name_reg = allocReg();
            int name_ki = stringConstant(field.name.identifier);
            emitLoadK(name_reg, name_ki);
            set_field(member_reg, "name", name_reg);

            int type_reg = allocReg();
            compileStructTypeRefValue(field.type, type_reg);
            set_field(member_reg, "type", type_reg);

            if (field.type.array_count > 0) {
                int count_reg = allocReg();
                int count_ki = current_->proto->addIntConstant((int64_t)field.type.array_count);
                emitLoadK(count_reg, count_ki);
                set_field(member_reg, "count", count_reg);
            }

            if (field.has_explicit_offset) {
                int offset_reg = allocReg();
                int offset_ki = current_->proto->addIntConstant(field.offset);
                emitLoadK(offset_reg, offset_ki);
                set_field(member_reg, "offset", offset_reg);
            }
        } else {
            int nested_reg = allocReg();
            compileStructMembersArray(members[i].as.group_def.members,
                                      members[i].as.group_def.member_count,
                                      nested_reg);
            set_field(member_reg, "members", nested_reg);
        }

        int idx_ki = current_->proto->addIntConstant((int64_t)i);
        emitABC(OP_INDEX_SET, (uint8_t)array_reg, makeRK(idx_ki), (uint8_t)member_reg);
        setFreeReg(save);
    }
}

void Compiler::compileStructStmt(StructStmt* stmt) {
    currentLine_ = stmt->keyword.line;

    int base = current_->free_reg;
    int func_reg = allocReg();
    emitGetGlobal(func_reg, "__define_struct");

    int name_reg = allocReg();
    int name_ki = stringConstant(stmt->name.identifier);
    emitLoadK(name_reg, name_ki);

    int spec_reg = allocReg();
    emitABC(OP_NEWTABLE, (uint8_t)spec_reg, 0, 2);

    auto set_spec_field = [&](const char* key_name, int value_reg) {
        int key_ki = stringConstant(key_name);
        emitABC(OP_INDEX_SET, (uint8_t)spec_reg, makeRK(key_ki), (uint8_t)value_reg);
    };

    int layout_reg = allocReg();
    int layout_ki = stringConstant(stmt->layout_kind == STRUCT_LAYOUT_PACKED ? "packed" : "native");
    emitLoadK(layout_reg, layout_ki);
    set_spec_field("layout", layout_reg);

    int members_reg = allocReg();
    compileStructMembersArray(stmt->members, stmt->member_count, members_reg);
    set_spec_field("members", members_reg);

    emitABC(OP_CALL, (uint8_t)func_reg, 3, 2);
    setFreeReg(base);

    if (current_->scope_depth > 0) {
        int reg = addLocal(stmt->name.identifier, false);
        current_->locals.back().inferred_type = VAL_USERDATA;
        if (reg != func_reg) {
            emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)func_reg, 0);
        }
    } else {
        int reg = allocReg();
        if (reg != func_reg) {
            emitABC(OP_MOVE, (uint8_t)reg, (uint8_t)func_reg, 0);
        }
        emitSetGlobal(reg, stmt->name.identifier);
        global_types_[stmt->name.identifier] = VAL_USERDATA;
        setFreeReg(base);
    }
}

// ============================================================================
// ============================================================================
// Loop-invariant global hoisting — collect global names used as call targets
// ============================================================================

void Compiler::collectGlobalCallNamesFromExpr(Expr* expr,
                                               std::unordered_set<std::string>& names) {
    if (!expr) return;
    switch (expr->type) {
        case EXPR_CALL: {
            CallExpr* c = &expr->as.call;
            if (c->callee->type == EXPR_VARIABLE) {
                const char* name = c->callee->as.variable.name.identifier;
                if (name && resolveLocal(name) < 0 &&
                    resolveUpvalue(current_, name) < 0) {
                    names.insert(name);
                }
            }
            collectGlobalCallNamesFromExpr(c->callee, names);
            for (size_t i = 0; i < c->arg_count; i++)
                collectGlobalCallNamesFromExpr(c->arguments[i], names);
            break;
        }
        case EXPR_BINARY:
            collectGlobalCallNamesFromExpr(expr->as.binary.left, names);
            collectGlobalCallNamesFromExpr(expr->as.binary.right, names);
            break;
        case EXPR_UNARY:
            collectGlobalCallNamesFromExpr(expr->as.unary.right, names);
            break;
        case EXPR_ASSIGNMENT:
            collectGlobalCallNamesFromExpr(expr->as.assignment.target, names);
            collectGlobalCallNamesFromExpr(expr->as.assignment.value, names);
            break;
        case EXPR_GROUPING:
            collectGlobalCallNamesFromExpr(expr->as.grouping.expression, names);
            break;
        case EXPR_ARRAY_LITERAL:
            for (size_t i = 0; i < expr->as.array_literal.element_count; i++)
                collectGlobalCallNamesFromExpr(expr->as.array_literal.elements[i], names);
            break;
        case EXPR_ARRAY_INDEX:
            collectGlobalCallNamesFromExpr(expr->as.array_index.array, names);
            collectGlobalCallNamesFromExpr(expr->as.array_index.index, names);
            break;
        case EXPR_TABLE_LITERAL:
            for (size_t i = 0; i < expr->as.table_literal.pair_count; i++) {
                collectGlobalCallNamesFromExpr(expr->as.table_literal.pairs[i].key, names);
                collectGlobalCallNamesFromExpr(expr->as.table_literal.pairs[i].value, names);
            }
            break;
        case EXPR_TABLE_INDEX:
            collectGlobalCallNamesFromExpr(expr->as.table_index.table, names);
            collectGlobalCallNamesFromExpr(expr->as.table_index.index, names);
            break;
        case EXPR_TABLE_DOT:
        case EXPR_METHOD_DOT:
            collectGlobalCallNamesFromExpr(expr->as.table_dot.table, names);
            break;
        case EXPR_TERNARY:
            collectGlobalCallNamesFromExpr(expr->as.ternary.condition, names);
            collectGlobalCallNamesFromExpr(expr->as.ternary.then_expr, names);
            collectGlobalCallNamesFromExpr(expr->as.ternary.else_expr, names);
            break;
        case EXPR_SPAWN:
            collectGlobalCallNamesFromExpr(expr->as.spawn.callee, names);
            for (size_t i = 0; i < expr->as.spawn.arg_count; i++)
                collectGlobalCallNamesFromExpr(expr->as.spawn.arguments[i], names);
            break;
        case EXPR_AWAIT:
            collectGlobalCallNamesFromExpr(expr->as.await.operand, names);
            break;
        case EXPR_SHARED:
            collectGlobalCallNamesFromExpr(expr->as.shared.operand, names);
            break;
        case EXPR_ATOMIC:
            collectGlobalCallNamesFromExpr(expr->as.atomic.body, names);
            break;
        default:
            break;
    }
}

void Compiler::collectGlobalCallNames(Stmt* stmt,
                                       std::unordered_set<std::string>& names) {
    if (!stmt) return;
    switch (stmt->type) {
        case STMT_EXPRESSION:
            collectGlobalCallNamesFromExpr(stmt->as.expression.expression, names);
            break;
        case STMT_PRINT:
            collectGlobalCallNamesFromExpr(stmt->as.print.expression, names);
            break;
        case STMT_VAR:
            collectGlobalCallNamesFromExpr(stmt->as.var.initializer, names);
            break;
        case STMT_BLOCK:
            for (size_t i = 0; i < stmt->as.block.count; i++)
                collectGlobalCallNames(stmt->as.block.statements[i], names);
            break;
        case STMT_IF:
            collectGlobalCallNamesFromExpr(stmt->as.if_stmt.condition, names);
            collectGlobalCallNames(stmt->as.if_stmt.then_branch, names);
            collectGlobalCallNames(stmt->as.if_stmt.else_branch, names);
            break;
        case STMT_WHILE:
            collectGlobalCallNamesFromExpr(stmt->as.while_stmt.condition, names);
            collectGlobalCallNames(stmt->as.while_stmt.body, names);
            break;
        case STMT_FOR:
            collectGlobalCallNames(stmt->as.for_stmt.initializer, names);
            collectGlobalCallNamesFromExpr(stmt->as.for_stmt.condition, names);
            collectGlobalCallNamesFromExpr(stmt->as.for_stmt.increment, names);
            collectGlobalCallNames(stmt->as.for_stmt.body, names);
            break;
        case STMT_FOR_IN:
            collectGlobalCallNamesFromExpr(stmt->as.for_in_stmt.iterable, names);
            collectGlobalCallNames(stmt->as.for_in_stmt.body, names);
            break;
        case STMT_RETURN:
            collectGlobalCallNamesFromExpr(stmt->as.return_stmt.value, names);
            break;
        case STMT_THROW:
            collectGlobalCallNamesFromExpr(stmt->as.throw_stmt.value, names);
            break;
        case STMT_TRY_CATCH:
            for (size_t i = 0; i < stmt->as.try_catch_stmt.try_body_count; i++)
                collectGlobalCallNames(stmt->as.try_catch_stmt.try_body[i], names);
            for (size_t i = 0; i < stmt->as.try_catch_stmt.catch_body_count; i++)
                collectGlobalCallNames(stmt->as.try_catch_stmt.catch_body[i], names);
            if (stmt->as.try_catch_stmt.finally_body) {
                for (size_t i = 0; i < stmt->as.try_catch_stmt.finally_body_count; i++)
                    collectGlobalCallNames(stmt->as.try_catch_stmt.finally_body[i], names);
            }
            break;
        case STMT_SWITCH:
            collectGlobalCallNamesFromExpr(stmt->as.switch_stmt.discriminant, names);
            for (size_t i = 0; i < stmt->as.switch_stmt.case_count; i++) {
                SwitchCase* sc = stmt->as.switch_stmt.cases[i];
                collectGlobalCallNamesFromExpr(sc->guard, names);
                for (size_t j = 0; j < sc->body_count; j++)
                    collectGlobalCallNames(sc->body[j], names);
            }
            if (stmt->as.switch_stmt.default_body) {
                for (size_t j = 0; j < stmt->as.switch_stmt.default_body_count; j++)
                    collectGlobalCallNames(stmt->as.switch_stmt.default_body[j], names);
            }
            break;
        default:
            break;
    }
}

// hoistLoopGlobals — pre-load globals used as call targets before a loop body.
// Returns the number of registers consumed (for cleanup after loop).
int Compiler::hoistLoopGlobals(Stmt* body) {
    std::unordered_set<std::string> all_names;
    collectGlobalCallNames(body, all_names);
    // Only hoist globals whose binding cannot change: readonly function
    // globals. Hoisting a mutable global serves a stale copy for the whole
    // loop if the body (or anything it calls) reassigns it.
    std::unordered_set<std::string> globals;
    for (const auto& name : all_names)
        if (readonly_function_globals_.count(name)) globals.insert(name);
    if (globals.empty()) return 0;

    HoistedGlobals hg;
    for (const auto& name : globals) {
        std::string local_name = "(hoisted:" + name + ")";
        int reg = addLocal(pool_->intern(local_name.c_str())->data);
        if (!emitReadonlyGlobalConstant(reg, name.c_str())) {
            emitGetGlobal(reg, name.c_str());
        }
        hg.entries.push_back({name, reg});
    }
    hoisted_globals_stack_.push_back(std::move(hg));
    return (int)globals.size();
}

// Peephole optimizer — fuse common instruction sequences into superinstructions
// ============================================================================

void Compiler::peepholeOptimize(Prototype* proto) {
    auto& code = proto->code;
    auto& lines = proto->line_info;
    size_t n = code.size();
    if (n < 2) return;

    // Build a set of jump targets so we don't fuse across them.
    // Any instruction that is a jump target cannot be the second half of a fused pair.
    std::vector<bool> is_target(n, false);
    for (size_t i = 0; i < n; i++) {
        OpCode op = (OpCode)DECODE_OP(code[i]);
        const auto& info = opcode_info(op);

        if (info.format == FMT_ABC_D) {
            i += 2; // skip inline data words
            continue;
        }
        if (info.format == FMT_FUSED2) {
            i += 1; // skip fused second word
            continue;
        }

        int target = -1;
        if (info.format == FMT_sBx) {
            int offset = DECODE_sBx_wide(code[i]);
            target = (int)i + 1 + offset;
        } else if (info.format == FMT_AsBx) {
            if (op == OP_TESTJMP || op == OP_TRY_BEGIN ||
                op == OP_IFORPREP || op == OP_IFORLOOP) {
                // OP_TRY_BEGIN's sBx is its pc-relative catch offset: it is a
                // jump target like any other and must survive fusion, or the
                // catch handler lands past (or inside) the real catch block.
                int offset = DECODE_sBx(code[i]);
                target = (int)i + 1 + offset;
            }
        }
        if (target >= 0 && target < (int)n) {
            is_target[target] = true;
        }
    }

    // Scan for fusible pairs. We build a new code/lines vector in place.
    std::vector<uint32_t> new_code;
    std::vector<int> new_lines;
    new_code.reserve(n);
    new_lines.reserve(n);

    // Map from old instruction index to new instruction index for jump patching.
    std::vector<int> remap(n, -1);

    for (size_t i = 0; i < n; i++) {
        remap[i] = (int)new_code.size();
        OpCode op = (OpCode)DECODE_OP(code[i]);
        const auto& info = opcode_info(op);

        // Skip multi-word instructions (copy them verbatim)
        if (info.format == FMT_ABC_D) {
            new_code.push_back(code[i]);
            new_lines.push_back(lines[i]);
            if (i + 1 < n) { remap[i+1] = (int)new_code.size(); new_code.push_back(code[i+1]); new_lines.push_back(lines[i+1]); }
            if (i + 2 < n) { remap[i+2] = (int)new_code.size(); new_code.push_back(code[i+2]); new_lines.push_back(lines[i+2]); }
            i += 2;
            continue;
        }
        if (info.format == FMT_FUSED2) {
            new_code.push_back(code[i]);
            new_lines.push_back(lines[i]);
            if (i + 1 < n) { remap[i+1] = (int)new_code.size(); new_code.push_back(code[i+1]); new_lines.push_back(lines[i+1]); }
            i += 1;
            continue;
        }

        // Pattern 1: MOVE A,B,_ + ADDI/SUBI/MULI A,sBx  =>  MOVE_ADDI/_MULI
        if (op == OP_MOVE && i + 1 < n && !is_target[i + 1]) {
            OpCode op2 = (OpCode)DECODE_OP(code[i + 1]);
            if (op2 == OP_ADDI || op2 == OP_SUBI || op2 == OP_MULI) {
                uint8_t move_a = DECODE_A(code[i]);
                uint8_t move_b = DECODE_B(code[i]);
                uint8_t addi_a = DECODE_A(code[i + 1]);
                if (move_a == addi_a) {
                    new_code.push_back(ENCODE_ABC(
                        op2 == OP_MULI ? OP_MOVE_MULI : OP_MOVE_ADDI,
                        move_a, move_b, 0));
                    new_lines.push_back(lines[i]);
                    remap[i + 1] = (int)new_code.size();
                    // SUBI is rewritten as ADDI with a negated immediate at
                    // fusion time, keeping the hot handler branch-free.
                    uint32_t data_word = code[i + 1];
                    if (op2 == OP_SUBI)
                        data_word = ENCODE_AsBx(OP_ADDI, addi_a, -DECODE_sBx(code[i + 1]));
                    new_code.push_back(data_word);
                    new_lines.push_back(lines[i + 1]);
                    i++;
                    continue;
                }
            }
        }

        // Pattern 1a2: AGET x,arr,i + ADD s,s,x + TYPECHECK_LOCKED s
        //   =>  AGET_ADD_CHECK (the `sum = sum + arr[i]` accumulator).
        if (op == OP_AGET && i + 2 < n && !is_target[i + 1] && !is_target[i + 2]) {
            OpCode op2 = (OpCode)DECODE_OP(code[i + 1]);
            OpCode op3 = (OpCode)DECODE_OP(code[i + 2]);
            if (op2 == OP_ADD && op3 == OP_TYPECHECK_LOCKED) {
                uint8_t aget_a = DECODE_A(code[i]);
                uint8_t add_a = DECODE_A(code[i + 1]);
                uint8_t add_b = DECODE_B(code[i + 1]);
                uint8_t add_c = DECODE_C(code[i + 1]);
                if (add_a == add_b && add_c == aget_a && !IS_CONSTANT(add_c) &&
                    add_a != aget_a && DECODE_A(code[i + 2]) == add_a) {
                    new_code.push_back(ENCODE_ABC(OP_AGET_ADD_CHECK, add_a, 0, 0));
                    new_lines.push_back(lines[i]);
                    remap[i + 1] = (int)new_code.size();
                    new_code.push_back(code[i]);       // AGET word
                    new_lines.push_back(lines[i + 1]);
                    remap[i + 2] = (int)new_code.size();
                    new_code.push_back(code[i + 2]);   // TYPECHECK word
                    new_lines.push_back(lines[i + 2]);
                    i += 2;
                    continue;
                }
            }
        }

        // Pattern 1b: AGET k,arr,i + INDEX_GET d,tbl,k  =>  AGET_INDEX_GET
        // (table lookup keyed by an array element — the fused handler borrows
        // the element without the register round-trip). Key operand must be
        // the AGET's dest register (not an RK constant).
        if (op == OP_AGET && i + 1 < n && !is_target[i + 1]) {
            OpCode op2 = (OpCode)DECODE_OP(code[i + 1]);
            if (op2 == OP_INDEX_GET) {
                uint8_t aget_a = DECODE_A(code[i]);
                uint8_t ig_c = DECODE_C(code[i + 1]);
                uint8_t ig_a = DECODE_A(code[i + 1]);
                uint8_t ig_b = DECODE_B(code[i + 1]);
                if (!IS_CONSTANT(ig_c) && ig_c == aget_a &&
                    ig_a != aget_a && ig_b != aget_a) {
                    new_code.push_back(ENCODE_ABC(OP_AGET_INDEX_GET, ig_a, ig_b, aget_a));
                    new_lines.push_back(lines[i]);
                    remap[i + 1] = (int)new_code.size();
                    new_code.push_back(code[i]);   // original AGET as the data word
                    new_lines.push_back(lines[i + 1]);
                    i++;
                    continue;
                }
            }
        }

        // Pattern 1c: ADD a,b,c + TYPECHECK_LOCKED a  =>  ADD_CHECK
        // (the `locked = locked + x` accumulator pattern).
        if (op == OP_ADD && i + 1 < n && !is_target[i + 1]) {
            OpCode op2 = (OpCode)DECODE_OP(code[i + 1]);
            if (op2 == OP_TYPECHECK_LOCKED &&
                DECODE_A(code[i + 1]) == DECODE_A(code[i])) {
                new_code.push_back(ENCODE_ABC(OP_ADD_CHECK, DECODE_A(code[i]),
                                              DECODE_B(code[i]), DECODE_C(code[i])));
                new_lines.push_back(lines[i]);
                remap[i + 1] = (int)new_code.size();
                new_code.push_back(code[i + 1]);   // TYPECHECK word
                new_lines.push_back(lines[i + 1]);
                i++;
                continue;
            }
        }

        // Pattern 2: GETGLOBAL A,Bx + INDEX_GET/GETFIELD A,A,RK(C)
        //   =>  GETGLOBAL_INDEX_GET (the data word keeps its own opcode, so
        //       the fused handler replays whichever access op was fused).
        if (op == OP_GETGLOBAL && i + 1 < n && !is_target[i + 1]) {
            OpCode op2 = (OpCode)DECODE_OP(code[i + 1]);
            if (op2 == OP_INDEX_GET || op2 == OP_GETFIELD) {
                uint8_t gg_a = DECODE_A(code[i]);
                uint16_t gg_bx = DECODE_Bx(code[i]);
                uint8_t gt_a = DECODE_A(code[i + 1]);
                uint8_t gt_b = DECODE_B(code[i + 1]);
                if (gg_a == gt_a && gg_a == gt_b) {
                    new_code.push_back(ENCODE_ABx(OP_GETGLOBAL_INDEX_GET, gg_a, gg_bx));
                    new_lines.push_back(lines[i]);
                    remap[i + 1] = (int)new_code.size();
                    new_code.push_back(code[i + 1]); // keep INDEX_GET encoding as data word
                    new_lines.push_back(lines[i + 1]);
                    i++;
                    continue;
                }
            }
        }

        // Pattern 3: GETGLOBAL A,Bx + CALL/CALL_PLAIN A,B,C  =>  fused GETGLOBAL_CALL(_PLAIN)
        if (op == OP_GETGLOBAL && i + 1 < n && !is_target[i + 1]) {
            OpCode op2 = (OpCode)DECODE_OP(code[i + 1]);
            if (op2 == OP_CALL || op2 == OP_CALL_PLAIN) {
                uint8_t gg_a = DECODE_A(code[i]);
                uint16_t gg_bx = DECODE_Bx(code[i]);
                uint8_t call_a = DECODE_A(code[i + 1]);
                if (gg_a == call_a) {
                    OpCode fused = (op2 == OP_CALL_PLAIN) ? OP_GETGLOBAL_CALL_PLAIN
                                                          : OP_GETGLOBAL_CALL;
                    new_code.push_back(ENCODE_ABx(fused, gg_a, gg_bx));
                    new_lines.push_back(lines[i]);
                    remap[i + 1] = (int)new_code.size();
                    new_code.push_back(code[i + 1]); // keep CALL encoding as data word
                    new_lines.push_back(lines[i + 1]);
                    i++;
                    continue;
                }
            }
        }

        // No fusion — copy verbatim
        new_code.push_back(code[i]);
        new_lines.push_back(lines[i]);
    }

    // Fill any unmapped positions (shouldn't happen, but safety)
    for (size_t i = 0; i < n; i++) {
        if (remap[i] < 0) {
            remap[i] = (i > 0) ? remap[i - 1] : 0;
        }
    }

    // Remap jump targets in the new code
    for (size_t i = 0; i < new_code.size(); i++) {
        OpCode op = (OpCode)DECODE_OP(new_code[i]);
        const auto& info = opcode_info(op);

        if (info.format == FMT_ABC_D) { i += 2; continue; }
        if (info.format == FMT_FUSED2) { i += 1; continue; }

        bool is_jump = false;
        int old_target = -1;

        if (info.format == FMT_sBx) {
            // Find original instruction index for this new position
            // We need the reverse map: new_i -> old_i
            // Instead, compute old target from the old offset stored in the instruction
            // Since we kept the original instruction encoding, the offset is relative
            // to the original position. We need to find the original index.
            is_jump = true;
        } else if (info.format == FMT_AsBx) {
            if (op == OP_TESTJMP || op == OP_TRY_BEGIN ||
                op == OP_IFORPREP || op == OP_IFORLOOP) {
                is_jump = true;
            }
        }

        if (!is_jump) continue;

        // Find the original instruction index that maps to new index i
        int orig_i = -1;
        for (size_t j = 0; j < n; j++) {
            if (remap[j] == (int)i) { orig_i = (int)j; break; }
        }
        if (orig_i < 0) continue;

        if (info.format == FMT_sBx) {
            int old_offset = DECODE_sBx_wide(new_code[i]);
            old_target = orig_i + 1 + old_offset;
            if (old_target >= 0 && old_target < (int)n) {
                int new_target = remap[old_target];
                int new_offset = new_target - ((int)i + 1);
                new_code[i] = ENCODE_sBx(op, new_offset);
            }
        } else {
            uint8_t a = DECODE_A(new_code[i]);
            int old_offset = DECODE_sBx(new_code[i]);
            old_target = orig_i + 1 + old_offset;
            if (old_target >= 0 && old_target < (int)n) {
                int new_target = remap[old_target];
                int new_offset = new_target - ((int)i + 1);
                new_code[i] = ENCODE_AsBx(op, a, new_offset);
            }
        }
    }

    code = std::move(new_code);
    lines = std::move(new_lines);

    computeAllScalarRegisters(proto);
}

// Conservative whitelist scan: the proto's registers can never hold a
// refcounted Value iff every instruction's register writes are provably
// scalar. Returns then skip the dead-register clear loop. Anything not on
// the list — MOVE (copies anything), generic ADD (string concat), loads of
// constants/globals/fields, closures, generic CALL — keeps the default
// "must clear". Direct calls are scalar only when the target prototype's
// declared return type is scalar.
void Compiler::computeAllScalarRegisters(Prototype* proto) {
    const auto& code = proto->code;
    size_t n = code.size();
    for (size_t i = 0; i < n; i++) {
        OpCode op = (OpCode)DECODE_OP(code[i]);
        const auto& info = opcode_info(op);
        size_t skip = (info.format == FMT_ABC_D) ? 2
                    : (info.format == FMT_FUSED2) ? 1 : 0;
        switch (op) {
            // No register write at all (jumps, compares, checks, stores).
            case OP_JMP: case OP_RETURN: case OP_TYPECHECK_LOCKED:
            case OP_TYPELOCK: case OP_CANCEL_CHECK:
            case OP_LT: case OP_LE: case OP_EQ:
            case OP_LT_II: case OP_LE_II:
            case OP_LT_FF: case OP_LE_FF:
            case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI:
            case OP_EQI: case OP_NEI:
            // Scalar-only writes (numeric arithmetic, bools, loop counters).
            case OP_LOADINT: case OP_LOADBOOL: case OP_LOADNIL:
            case OP_ADD_II: case OP_SUB_II: case OP_MUL_II:
            case OP_ADD_FF: case OP_SUB_FF: case OP_MUL_FF:
            case OP_ADDI: case OP_SUBI: case OP_MULI: case OP_DIVI: case OP_MODI:
            case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_DIVK: case OP_MODK:
            case OP_MOVE_ADDI: case OP_MOVE_MULI:
            case OP_IFORPREP: case OP_IFORLOOP:
            case OP_SIZE:
            case OP_NOT:
                break;
            case OP_CALL_DIRECT:
            case OP_CALL_DIRECT_PLAIN: {
                // Resolve the target's declared return type. BX_MASK = self.
                uint16_t idx = DECODE_Bx(code[i]);
                Prototype* target = nullptr;
                if (idx == BX_MASK) target = proto;
                else if (idx & 0x8000u) {
                    uint16_t e = idx & 0x7FFFu;
                    if (e < proto->extern_protos.size()) target = proto->extern_protos[e];
                } else if (idx < proto->protos.size()) {
                    target = proto->protos[idx];
                }
                ValueType rt = target ? target->return_type : VAL_UNKNOWN;
                bool scalar = (rt == VAL_INT64 || rt == VAL_UINT64 ||
                               rt == VAL_FLOAT64 || rt == VAL_BOOL || rt == VAL_CHAR);
                if (!scalar) return;   // default false stands
                skip = 1;              // the fused CALL word
                break;
            }
            default:
                return;                // unknown/ref-capable op: must clear
        }
        i += skip;
    }
    proto->all_scalar_registers = true;
}

// --- Pragma ---

void Compiler::compilePragmaStmt(PragmaStmt* stmt) {
    currentLine_ = stmt->keyword.line;

    // override_behavior is consumed at COMPILE time: it decides how this
    // chunk's global writes are emitted (SETGLOBAL vs SETGLOBAL_FORCE) and
    // whether its functions become read-only. The runtime op is still
    // emitted below but its handler treats this pragma as a no-op.
    if (stmt->name.identifier && strcmp(stmt->name.identifier, "override_behavior") == 0) {
        const char* v = stmt->value.identifier ? stmt->value.identifier
                                               : stmt->value.literal.string;
        if (v && strcmp(v, "error") == 0)      override_mode_ = MOBIUS_OVERRIDE_ERROR;
        else if (v && strcmp(v, "warn") == 0)  override_mode_ = MOBIUS_OVERRIDE_WARN;
        else if (v && strcmp(v, "quiet") == 0) override_mode_ = MOBIUS_OVERRIDE_QUIET;
        else {
            compile_diag("Compile error [%s:%d]: override_behavior expects "
                    "error, warn, or quiet\n",
                    current_->proto->source.c_str(), currentLine_);
            had_error_ = true;
        }
    }

    int save = current_->free_reg;
    int reg = allocReg();

    const char* val = stmt->value.identifier;
    const char* sval = stmt->value.literal.string;

    if (val && strcmp(val, "true") == 0) {
        emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
    } else if (val && strcmp(val, "false") == 0) {
        emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 0);
    } else if (val) {
        int ki = stringConstant(val);
        emitLoadK(reg, ki);
    } else if (sval) {
        int ki = stringConstant(sval);
        emitLoadK(reg, ki);
    } else if (stmt->value.type == TOKEN_TRUE) {
        emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
    } else if (stmt->value.type == TOKEN_FALSE) {
        emitABC(OP_LOADBOOL, (uint8_t)reg, 0, 0);
    } else {
        emitABC(OP_LOADBOOL, (uint8_t)reg, 1, 0);
    }

    int name_ki = stringConstant(stmt->name.identifier);
    emitABx(OP_PRAGMA, (uint8_t)reg, (uint16_t)name_ki);

    setFreeReg(save);
}

// --- Ternary expression ---

int Compiler::compileTernary(TernaryExpr* expr, int dest) {
    int result_reg = (dest >= 0) ? dest : allocReg();

    std::vector<int> else_jumps;
    compileConditionJumps(expr->condition, else_jumps);

    compileExpr(expr->then_expr, result_reg);
    int jmp_end = emitJump();

    for (int j : else_jumps) patchJump(j);
    compileExpr(expr->else_expr, result_reg);
    patchJump(jmp_end);

    return result_reg;
}

// --- Function expression (lambda) ---

int Compiler::compileFunctionExpr(FunctionExpr* expr, int dest) {
    currentLine_ = expr->name.line;
    const char* name = expr->name.identifier ? expr->name.identifier : "<lambda>";

    bool saved_unreachable = unreachable_;
    unreachable_ = false;
    FunctionState* enclosing = current_;
    FunctionState child_fs;
    // Hoisted globals live in the enclosing function's registers; the
    // child must not resolve names to them (a closure in a loop that
    // called a hoisted global function read its own register instead).
    std::vector<HoistedGlobals> enclosing_hoisted;
    enclosing_hoisted.swap(hoisted_globals_stack_);
    child_fs.proto = new Prototype();
    child_fs.proto->globals = globals_;
    child_fs.proto->name = name;
    if (!enclosing->proto->source.empty())
        child_fs.proto->source = enclosing->proto->source;
    child_fs.enclosing = enclosing;
    child_fs.scope_depth = 0;
    child_fs.free_reg = 0;
    child_fs.max_reg = 0;

    if (expr->return_type != VAL_UNKNOWN)
        child_fs.proto->return_type = expr->return_type;

    current_ = &child_fs;

    beginScope();

    child_fs.proto->num_params = (int)expr->param_count;
    child_fs.proto->param_unwrap_on_entry.assign(expr->param_count, 0);
    std::vector<bool> param_needs_identity =
        compute_param_shared_identity_flags(expr->params, expr->param_count,
                                            expr->param_types,
                                            expr->body, expr->body_count,
                                            child_fs.proto->return_type);
    for (size_t i = 0; i < expr->param_count; i++) {
        bool maybe_shared = param_needs_identity[i];
        addLocal(expr->params[i].identifier, maybe_shared);
        if (expr->param_types && expr->param_types[i] != VAL_UNKNOWN)
            current_->locals.back().inferred_type = expr->param_types[i];
        child_fs.proto->param_unwrap_on_entry[i] = maybe_shared ? 0 : 1;
    }
    {
        bool any_annotated_param = false;
        for (size_t i = 0; i < expr->param_count; i++)
            if (expr->param_types && expr->param_types[i] != VAL_UNKNOWN)
                any_annotated_param = true;
        if (any_annotated_param) {
            child_fs.proto->param_type_hints.assign(expr->param_count, (int8_t)VAL_UNKNOWN);
            for (size_t i = 0; i < expr->param_count; i++)
                child_fs.proto->param_type_hints[i] = (int8_t)expr->param_types[i];
        }
    }
    child_fs.proto->min_params = emitParamDefaults(expr->param_defaults, expr->param_count);

    compileBlock(expr->body, expr->body_count);
    emitReturn(0, 0);
    endScope();

    Prototype* child_proto = child_fs.proto;
    child_proto->num_registers = child_fs.max_reg;
    peepholeOptimize(child_proto);   // see compileFunctionStmt

    current_ = enclosing;
    unreachable_ = saved_unreachable;
    hoisted_globals_stack_.swap(enclosing_hoisted);

    int proto_idx = (int)current_->proto->protos.size();
    current_->proto->protos.push_back(child_proto);

    int result_reg = (dest >= 0) ? dest : allocReg();
    emitABx(OP_CLOSURE, (uint8_t)result_reg, (uint16_t)proto_idx);

    return result_reg;
}

// --- For-in statement ---

void Compiler::compileForInStmt(ForInStmt* stmt) {
    currentLine_ = stmt->var_name.line;
    beginScope();

    int save = current_->free_reg;

    int iter_reg = addLocal("(for iterator)");
    int state_reg = addLocal("(for state)");
    addLocal("(for control)");

    uint8_t num_vars = 1;
    if (stmt->has_two_vars) {
        addLocal(stmt->var_name.identifier);   // R[A+3] = key
        addLocal(stmt->var_name2.identifier);  // R[A+4] = value
        num_vars = 2;
    } else {
        addLocal(stmt->var_name.identifier);   // R[A+3] = value
    }

    compileExpr(stmt->iterable, iter_reg);
    emitABC(OP_LOADNIL, (uint8_t)state_reg, 1, 0);

    LoopContext loop;
    loop.start_pc = (int)current_->proto->code.size();
    loop.scope_depth = current_->scope_depth;
    loop.open_trys_at_entry = current_->open_trys;
    current_->loops.push_back(loop);

    emitABC(OP_TFORLOOP, (uint8_t)iter_reg, 0, num_vars);

    int jmp_exit = emitJump();

    unreachable_ = false;
    compileStmt(stmt->body);

    int loop_offset = loop.start_pc - ((int)current_->proto->code.size() + 1);
    current_->proto->code.push_back(ENCODE_sBx(OP_JMP, loop_offset));
    current_->proto->line_info.push_back(currentLine_);

    patchJump(jmp_exit);

    for (int jmp : current_->loops.back().break_jumps) {
        patchJump(jmp);
    }
    current_->loops.pop_back();
    endScope();
    setFreeReg(save);
    unreachable_ = false;
}

// --- Try-catch ---

void Compiler::compileTryCatchStmt(TryCatchStmt* stmt) {
    currentLine_ = stmt->catch_var.line;
    beginScope();

    int save = current_->free_reg;
    int catch_var_reg = addLocal(stmt->catch_var.identifier);

    // finally always runs. Normal completion of try or catch falls into it
    // below; return/break/continue run it inline (emitFinallyExits); and a
    // throw out of the catch body lands in a guard handler that runs it and
    // rethrows. The guard catches into a hidden local (the name is not an
    // interned identifier, so no user variable can resolve to it).
    bool has_finally = stmt->finally_body && stmt->finally_body_count > 0;
    int rethrow_reg = has_finally ? addLocal("(finally)") : -1;
    if (has_finally) {
        current_->finallys.push_back(
            {stmt->finally_body, stmt->finally_body_count, current_->open_trys});
    }

    int try_begin_pc = emitAsBx(OP_TRY_BEGIN, (uint8_t)catch_var_reg, 0);

    current_->open_trys++;
    unreachable_ = false;
    // The try and catch bodies are scopes of their own. Without them a
    // local declared in the try body stayed visible in catch and finally,
    // where its register held whatever was there when the exception hit
    // (typically the thrown value).
    beginScope();
    compileBlock(stmt->try_body, stmt->try_body_count);
    endScope();
    bool try_unreachable = unreachable_;

    emitABC(OP_TRY_END, 0, 0, 0);
    current_->open_trys--;   // handler is popped before the catch body runs
    int jmp_past_catch = emitJump();

    int catch_target = (int)current_->proto->code.size();
    int offset = catch_target - (try_begin_pc + 1);
    current_->proto->code[try_begin_pc] = ENCODE_AsBx(OP_TRY_BEGIN, (uint8_t)catch_var_reg, offset);

    int guard_pc = -1;
    if (has_finally) {
        guard_pc = emitAsBx(OP_TRY_BEGIN, (uint8_t)rethrow_reg, 0);
        current_->open_trys++;
    }

    unreachable_ = false;
    beginScope();
    compileBlock(stmt->catch_body, stmt->catch_body_count);
    endScope();
    bool catch_unreachable = unreachable_;

    int jmp_past_guard = -1;
    if (has_finally) {
        emitABC(OP_TRY_END, 0, 0, 0);
        current_->open_trys--;
        current_->finallys.pop_back();
        jmp_past_guard = emitJump();

        // The catch body threw: run finally, then rethrow.
        int pad = (int)current_->proto->code.size();
        current_->proto->code[guard_pc] =
            ENCODE_AsBx(OP_TRY_BEGIN, (uint8_t)rethrow_reg, pad - (guard_pc + 1));
        unreachable_ = false;
        beginScope();
        compileBlock(stmt->finally_body, stmt->finally_body_count);
        endScope();
        if (!unreachable_) emitABC(OP_THROW, (uint8_t)rethrow_reg, 0, 0);
    }

    patchJump(jmp_past_catch);
    if (jmp_past_guard >= 0) patchJump(jmp_past_guard);

    bool finally_unreachable = false;
    if (has_finally) {
        unreachable_ = false;
        beginScope();
        compileBlock(stmt->finally_body, stmt->finally_body_count);
        endScope();
        finally_unreachable = unreachable_;
    }

    unreachable_ = (try_unreachable && catch_unreachable) || finally_unreachable;
    endScope();
    setFreeReg(save);
}

// Default parameter values: at function entry, a parameter that is nil (its
// argument was omitted or passed as nil) gets its default, evaluated on each
// call; a default may use earlier parameters. Parameters occupy registers
// 0..n-1. Returns the number of required parameters (those before the first
// default), for the call-site arity check.
int Compiler::emitParamDefaults(Expr** defaults, size_t count) {
    if (!defaults) return (int)count;
    int required = (int)count;
    for (size_t i = 0; i < count; i++) {
        if (!defaults[i]) continue;
        if (required == (int)count) required = (int)i;
        // TYPEIS with A=0 skips the next instruction (the jump past the
        // default) when the parameter is nil. A type test, not ==, so a
        // table argument's __eq is never called.
        emitABC(OP_TYPEIS, 0, (uint8_t)i, (uint8_t)VAL_NIL);
        int skip = emitJump();
        int save = current_->free_reg;
        bool saved_unreachable = unreachable_;
        int reg = compileExpr(defaults[i], (int)i);
        if (reg != (int)i) emitABC(OP_MOVE, (uint8_t)i, (uint8_t)reg, 0);
        unreachable_ = saved_unreachable;
        setFreeReg(save);
        patchJump(skip);
    }
    return required;
}

// Leaving try statements early (return, break, continue): pop the handlers
// of the try regions being exited and run the finally body of each one that
// has it, innermost first, down to stop_open_trys handlers. Each finally
// body runs with only the handlers and finally contexts outside its own try
// statement, so a return or throw inside it behaves as it would there.
void Compiler::emitFinallyExits(int stop_open_trys) {
    int level = current_->open_trys;
    std::vector<FunctionState::FinallyContext> saved = current_->finallys;
    for (int i = (int)saved.size() - 1; i >= 0; i--) {
        const auto& ctx = saved[i];
        if (ctx.open_trys_outside < stop_open_trys) break;
        for (; level > ctx.open_trys_outside; level--) emitABC(OP_TRY_END, 0, 0, 0);

        int saved_open = current_->open_trys;
        bool saved_unreachable = unreachable_;
        int saved_line = currentLine_;
        current_->open_trys = ctx.open_trys_outside;
        current_->finallys.assign(saved.begin(), saved.begin() + i);
        unreachable_ = false;
        beginScope();
        compileBlock(ctx.body, ctx.count);
        endScope();
        current_->open_trys = saved_open;
        current_->finallys = saved;
        unreachable_ = saved_unreachable;
        currentLine_ = saved_line;
    }
    for (; level > stop_open_trys; level--) emitABC(OP_TRY_END, 0, 0, 0);
}

// --- Throw ---

void Compiler::compileThrowStmt(ThrowStmt* stmt) {
    currentLine_ = stmt->keyword.line;

    int save = current_->free_reg;
    int reg = allocReg();

    if (stmt->value) {
        compileExpr(stmt->value, reg);
    } else {
        emitABC(OP_LOADNIL, (uint8_t)reg, 0, 0);
    }

    emitABC(OP_THROW, (uint8_t)reg, 0, 0);
    setFreeReg(save);
}

// OP_SPAWN A B C -- spawn function R[B] with C-1 args; result (future) into R[A]
// Expressions that store into their destination register before they have
// read all of their operands: array and table literals (the new container
// goes into dest first), and/or (the left value goes into dest first), and
// a ternary or grouping that yields one of those.
bool Compiler::writesDestBeforeOperands(Expr* e) {
    if (!e) return false;
    switch (e->type) {
        case EXPR_ARRAY_LITERAL:
        case EXPR_TABLE_LITERAL:
            return true;
        case EXPR_BINARY: {
            TokenType op = e->as.binary.op.type;
            return op == TOKEN_AND || op == TOKEN_AND_AND || op == TOKEN_OR || op == TOKEN_OR_OR;
        }
        case EXPR_GROUPING:
            return writesDestBeforeOperands(e->as.grouping.expression);
        case EXPR_TERNARY:
            return writesDestBeforeOperands(e->as.ternary.then_expr) ||
                   writesDestBeforeOperands(e->as.ternary.else_expr);
        default:
            return false;
    }
}

bool Compiler::constantValueOf(Expr* e, Value* out) {
    if (!e) return false;
    switch (e->type) {
        case EXPR_LITERAL:
            *out = e->as.literal.value;
            return true;
        case EXPR_GROUPING:
            return constantValueOf(e->as.grouping.expression, out);
        case EXPR_UNARY: {
            Value v;
            if (e->as.unary.op.type != TOKEN_MINUS || !constantValueOf(e->as.unary.right, &v))
                return false;
            if (v.type == VAL_INT64) {
                *out = make_int64_value((int64_t)(0 - (uint64_t)v.as.i64));   // wraps
                return true;
            }
            if (v.type == VAL_FLOAT64) {
                *out = make_float_value(-v.as.double_val);
                return true;
            }
            return false;
        }
        case EXPR_VARIABLE: {
            const char* name = e->as.variable.name.identifier;
            if (!name) return false;
            auto it = const_values_.find(name);
            if (it == const_values_.end()) return false;
            // A local or captured variable of the same name shadows it.
            for (FunctionState* fs = current_; fs; fs = fs->enclosing) {
                for (const Local& l : fs->locals)
                    if (l.name == name) return false;
            }
            *out = it->second;
            return true;
        }
        default:
            return false;
    }
}

// Assigning to a const is a compile error. The nearest binding of `name`
// decides: a local of this or an enclosing function (a captured const), or
// a top-level const of this chunk. Returns true (after reporting) when the
// assignment must be rejected.
bool Compiler::rejectConstAssignment(const char* name, int line) {
    if (!name) return false;
    bool is_const = false;
    bool found = false;
    for (FunctionState* fs = current_; fs && !found; fs = fs->enclosing) {
        for (int i = (int)fs->locals.size() - 1; i >= 0; i--) {
            if (fs->locals[i].name == name) {
                is_const = fs->locals[i].is_const;
                found = true;
                break;
            }
        }
    }
    if (!found) is_const = const_globals_.count(name) > 0;
    if (!is_const) return false;
    compile_diag("Compile error [%s:%d]: cannot assign to const '%s'\n",
            current_->proto->source.c_str(), line, name);
    had_error_ = true;
    return true;
}

// `spawn f(...)` where f is a top-level function of this chunk: report a
// non-shared top-level var used by f or by the top-level functions it
// references, at compile time. Other spawns (closures, methods, functions
// from elsewhere) are left to the runtime check.
void Compiler::checkSpawnedFunction(Expr* callee) {
    if (!callee || callee->type != EXPR_VARIABLE || !callee->as.variable.name.identifier) return;
    const char* name = callee->as.variable.name.identifier;
    if (resolveLocal(name) >= 0 || resolveUpvalue(current_, name) >= 0) return;

    UnsharedGlobalUse use;
    if (!find_unshared_global_use(name, top_level_decls_, &use)) return;

    std::string via;
    for (size_t i = 0; i < use.path.size(); i++) {
        if (i > 0) via += " -> ";
        via += use.path[i];
    }
    compile_diag("Compile error [%s:%d]: spawned function '%s' uses top-level variable '%s' "
                    "(line %d, via %s), which is not shared; declare it `shared var %s`, "
                    "or pass the value to the fiber as an argument\n",
            current_->proto->source.c_str(), callee->as.variable.name.line, name, use.var.c_str(),
            use.line, via.c_str(), use.var.c_str());
    had_error_ = true;
}

int Compiler::compileSpawn(SpawnExpr* expr, int dest) {
    // Without this the instruction carried the previous statement's line,
    // so errors at a spawn or await pointed one statement early.
    if (expr->line > 0) currentLine_ = expr->line;
    checkSpawnedFunction(expr->callee);
    int base = current_->free_reg;
    int func_reg = allocReg();

    compileExpr(expr->callee, func_reg);

    for (size_t i = 0; i < expr->arg_count; i++) {
        int arg_reg = allocReg();
        compileExpr(expr->arguments[i], arg_reg);
    }

    int nargs = (int)expr->arg_count + 1;

    int result_reg = (dest >= 0) ? dest : func_reg;
    emitABC(OP_SPAWN, (uint8_t)result_reg, (uint8_t)func_reg, (uint8_t)nargs);

    setFreeReg(base);
    if (dest < 0) {
        result_reg = allocReg();
        if (result_reg != func_reg) {
            emitABC(OP_MOVE, (uint8_t)result_reg, (uint8_t)func_reg, 0);
        }
    }
    return result_reg;
}

// OP_AWAIT A B -- await future in R[B], result into R[A]
int Compiler::compileAwait(AwaitExpr* expr, int dest) {
    if (expr->line > 0) currentLine_ = expr->line;   // see compileSpawn
    int save = current_->free_reg;
    int operand_reg = compileExpr(expr->operand);
    // Never write the result over the operand register: when the operand is a
    // plain local, compileExpr returns the local's own register, and reusing it
    // would overwrite the user's variable with the awaited result
    // (`var x = 1 + await f` used to leave `f` holding 42, not the future).
    if (dest >= 0) {
        emitABC(OP_AWAIT, (uint8_t)dest, (uint8_t)operand_reg, 0);
        // Release the operand's temporaries. Otherwise, in a call such as
        // f(await spawn g(), x), the spawn's register stays allocated and
        // every following argument lands one register too high.
        setFreeReg(save);
        return dest;
    }
    int result_reg = allocReg();
    emitABC(OP_AWAIT, (uint8_t)result_reg, (uint8_t)operand_reg, 0);
    return result_reg;
}

// OP_SHARE A -- mark R[A] as shared (deep propagation to nested containers)
int Compiler::compileShared(SharedExpr* expr, int dest) {
    int result_reg = compileExpr(expr->operand, dest);
    emitABC(OP_SHARE, (uint8_t)result_reg, 0, 0);
    return result_reg;
}

static Expr* findAtomicContainer(Expr* body) {
    if (!body) return nullptr;
    if (body->type == EXPR_ASSIGNMENT) {
        Expr* target = body->as.assignment.target;
        if (target->type == EXPR_VARIABLE) return target;
        if (target->type == EXPR_ARRAY_INDEX) return target->as.array_index.array;
        if (target->type == EXPR_TABLE_INDEX) return target->as.table_index.table;
        if (target->type == EXPR_TABLE_DOT)   return target->as.table_dot.table;
    }
    if (body->type == EXPR_VARIABLE) return body;
    if (body->type == EXPR_ARRAY_INDEX) return body->as.array_index.array;
    if (body->type == EXPR_TABLE_INDEX) return body->as.table_index.table;
    if (body->type == EXPR_TABLE_DOT)   return body->as.table_dot.table;
    return nullptr;
}

int Compiler::compileAtomic(AtomicExpr* expr, int dest) {
    Expr* container_expr = findAtomicContainer(expr->body);
    if (!container_expr) {
        compile_diag("Compile error [%s:%d]: atomic() requires an expression on a "
                "shared value or shared array/table element (e.g. atomic(counter = counter + 1))\n",
                current_->proto->source.c_str(), currentLine_);
        had_error_ = true;
        return -1;
    }

    // Claim the result register before the container's temporary. With
    // no dest the result used to land after the container, one register
    // past where the caller expected it: as a call argument, it shifted
    // every argument after it.
    int save = current_->free_reg;
    int result_reg = (dest >= 0) ? dest : allocReg();
    int container_reg = compileExpr(container_expr);
    emitABC(OP_ATOMIC_BEGIN, (uint8_t)container_reg, 0, 0);
    int body_reg = compileExpr(expr->body, result_reg);
    if (body_reg != result_reg)
        emitABC(OP_MOVE, (uint8_t)result_reg, (uint8_t)body_reg, 0);
    emitABC(OP_ATOMIC_END, (uint8_t)container_reg, 0, 0);
    setFreeReg(dest >= 0 ? save : result_reg + 1);
    return result_reg;
}
