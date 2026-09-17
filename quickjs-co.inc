/* Host-owned heap frames and dispatcher. Included by quickjs.c so private
 * interpreter state remains private; no native stack image survives a return.
 * License: same MIT terms as quickjs.c. */
static _Atomic uint64_t js_co_runtime_serial = 1;

#include "quickjs-co-c.inc"

static JSValue js_co_yield_boundary(JSContext *ctx, JSValueConst func,
    JSValueConst receiver, int argc, JSValueConst *argv, int flags)
{
    return JS_ThrowTypeError(ctx, "yield across unsupported C/VM boundary");
}

JSValue JSCoNewYieldFunction(JSContext *ctx)
{
    JSValue fn = JS_NewObjectProtoClass(ctx, ctx->function_proto, JS_CLASS_CO_YIELD);
    if (JS_IsException(fn)) return fn;
    JSValue name = JS_NewString(ctx, "coYield");
    if (JS_IsException(name)) { JS_FreeValue(ctx, fn); return JS_EXCEPTION; }
    if (JS_DefinePropertyValue(ctx, fn, JS_ATOM_name, name,
                               JS_PROP_CONFIGURABLE) < 0 ||
        JS_DefinePropertyValue(ctx, fn, JS_ATOM_length, js_int32(1),
                               JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, fn);
        return JS_EXCEPTION;
    }
    return fn;
}

static bool js_co_is_js(JSValueConst fn)
{
    return JS_IsObject(fn) && JS_VALUE_GET_OBJ(fn)->class_id == JS_CLASS_BYTECODE_FUNCTION &&
        JS_VALUE_GET_OBJ(fn)->u.func.function_bytecode->func_kind == JS_FUNC_NORMAL;
}

static JSCo *js_co_lookup(JSContext *ctx, JSCoHandle h)
{
    JSRuntime *rt = ctx->rt;
    if (!h.runtime_id || h.runtime_id != rt->co_runtime_id ||
        h.index >= rt->co_capacity || !rt->co_slots[h.index].co ||
        h.generation != rt->co_slots[h.index].generation) {
        JS_ThrowTypeError(ctx, "invalid, stale or foreign coroutine handle");
        return NULL;
    }
    return rt->co_slots[h.index].co;
}

int JSCoSetLimits(JSContext *ctx, uint32_t frames, uint32_t resumes)
{
    if (!frames || !resumes || ctx->rt->co_current) {
        JS_ThrowTypeError(ctx, "invalid limits or active coroutine");
        return -1;
    }
    ctx->rt->co_frame_limit = frames;
    ctx->rt->co_resume_limit = resumes;
    return 0;
}

int JSCoNew(JSContext *ctx, JSValueConst fn, JSValueConst receiver, JSCoHandle *out)
{
    JSRuntime *rt = ctx->rt;
    *out = (JSCoHandle){0};
    JSValueConst target = fn;
    while (JS_IsObject(target) && JS_VALUE_GET_OBJ(target)->class_id == JS_CLASS_BOUND_FUNCTION)
        target = JS_VALUE_GET_OBJ(target)->u.bound_function->func_obj;
    if (!js_co_is_js(target) && !(JS_IsObject(target) &&
            JS_VALUE_GET_OBJ(target)->class_id == JS_CLASS_CO_C_FUNCTION)) {
        JS_ThrowTypeError(ctx, "coroutine entry must be an ordinary bytecode function");
        return -1;
    }
    if (!rt->co_runtime_id) {
        rt->co_runtime_id = atomic_fetch_add(&js_co_runtime_serial, 1);
        if (!rt->co_runtime_id) abort(); /* 2^64 runtime identities exhausted */
    }
    if (!rt->co_capacity || rt->co_free_head == UINT32_MAX) {
        uint32_t old = rt->co_capacity, count = old ? old * 2 : 16;
        if (count < old || count > INT32_MAX / sizeof(JSCoSlot)) {
            JS_ThrowRangeError(ctx, "coroutine handle capacity exceeded"); return -1;
        }
        JSCoSlot *slots = js_realloc(ctx, rt->co_slots, (size_t)count * sizeof(*slots));
        if (!slots) return -1;
        rt->co_slots = slots;
        for (uint32_t i = old; i < count; i++) {
            slots[i].co = NULL; slots[i].generation = 1;
            slots[i].next = i + 1 == count ? UINT32_MAX : i + 1;
        }
        rt->co_capacity = count; rt->co_free_head = old;
    }
    JSCo *co = js_mallocz(ctx, sizeof(*co));
    if (!co) return -1;
    uint32_t index = rt->co_free_head;
    JSCoSlot *slot = &rt->co_slots[index];
    rt->co_free_head = slot->next;
    co->handle = (JSCoHandle){rt->co_runtime_id, slot->generation, index};
    co->ctx = JS_DupContext(ctx);
    co->entry = js_dup(fn); co->this_val = js_dup(receiver);
    co->input = co->yielded = JS_UNDEFINED;
    co->state = JSCO_NEW;
    slot->co = co; *out = co->handle;
    return 0;
}

int JSCoGetState(JSContext *ctx, JSCoHandle handle, JSCoState *out)
{
    JSCo *co = js_co_lookup(ctx, handle);
    if (!co) return -1;
    *out = co->state; return 0;
}

JSCoHandle JSCoCurrent(JSRuntime *rt)
{
    return rt->co_current ? rt->co_current->handle : (JSCoHandle){0};
}

static JSCoFrame *js_co_frame_new(JSContext *ctx, JSCo *co, JSValueConst fn,
    JSValueConst receiver, int argc, JSValueConst *argv)
{
    JSRuntime *rt = ctx->rt;
    if (co->frame_count >= (rt->co_frame_limit ? rt->co_frame_limit : 100000)) {
        JS_ThrowRangeError(ctx, "coroutine frame limit exceeded"); return NULL;
    }
    bool is_c = JS_VALUE_GET_OBJ(fn)->class_id == JS_CLASS_CO_C_FUNCTION;
    JSFunctionBytecode *b = is_c ? NULL : JS_VALUE_GET_OBJ(fn)->u.func.function_bytecode;
    JSCoFrame *f = js_mallocz(ctx, sizeof(*f));
    if (!f) return NULL;
    int n = b ? max_int(argc, b->arg_count) : argc;
    int vars = b ? b->var_count : 0, refs = b ? b->var_ref_count : 0;
    size_t count = (size_t)n + vars + (b ? b->stack_size : 0);
    JSValue *buf = js_malloc(ctx, (count ? count : 1) * sizeof(*buf) +
                                (size_t)refs * sizeof(JSVarRef *));
    if (!buf) { js_free(ctx, f); return NULL; }
    if (is_c) {
        f->c = js_mallocz(ctx, sizeof(*f->c));
        if (!f->c) { js_free(ctx, buf); js_free(ctx, f); return NULL; }
        f->c->rt = ctx->rt;
        f->c->next = ((JSCoCRecord *)JS_VALUE_GET_OBJ(fn)->u.opaque)->entry;
        f->c->event = JSCO_INITIAL;
        f->c->request_fn = f->c->request_this = JS_UNDEFINED;
    }
    f->parent = co->top;
    f->sf.prev_frame = f->parent ? &f->parent->sf : rt->current_stack_frame;
    f->sf.cur_func = js_dup(fn); f->this_val = js_dup(receiver);
    f->argc = argc; f->sf.arg_count = n;
    f->sf.is_strict_mode = b ? b->is_strict_mode : false;
    f->sf.arg_buf = buf; f->sf.var_buf = buf + n;
    f->sf.cur_sp = buf + n + vars;
    f->sf.cur_pc = b ? b->byte_code_buf : NULL;
    f->sf.var_ref_count = refs;
    f->sf.var_refs = (JSVarRef **)(buf + (count ? count : 1));
    for (int i = 0; i < refs; i++) f->sf.var_refs[i] = NULL;
    /* cur_gc_obj is NULL: the explicit live handle owns every frame value,
     * unlike generators whose lifetime is itself determined by JS reachability. */
    for (int i = 0; i < argc; i++) buf[i] = js_dup(argv[i]);
    for (int i = argc; i < n + vars; i++) buf[i] = JS_UNDEFINED;
    co->frame_count++;
    if (!co->root) co->root = f;
    return f;
}

static void js_co_frame_free(JSCo *co, JSCoFrame *f)
{
    JSContext *ctx = co->ctx;
    if (f->c) js_co_free_activation(ctx, f->c);
    close_var_refs(ctx->rt, &f->sf);
    for (JSValue *v = f->sf.arg_buf; v < f->sf.cur_sp; v++) JS_FreeValue(ctx, *v);
    JS_FreeValue(ctx, f->sf.cur_func); JS_FreeValue(ctx, f->this_val);
    js_free(ctx, f->sf.arg_buf);
    if (co->root == f) co->root = NULL;
    js_free(ctx, f); co->frame_count--;
}

int JSCoDestroy(JSContext *ctx, JSCoHandle handle)
{
    JSCo *co = js_co_lookup(ctx, handle);
    if (!co) return -1;
    if (co->state == JSCO_RUNNING || co->state == JSCO_NORMAL) {
        JS_ThrowTypeError(ctx, "cannot destroy running/normal coroutine"); return -1;
    }
    JSRuntime *rt = ctx->rt;
    JSCoSlot *slot = &rt->co_slots[handle.index];
    slot->co = NULL;
    if (++slot->generation == 0) abort();
    slot->next = rt->co_free_head; rt->co_free_head = handle.index;
    JSContext *owner = co->ctx;
    while (co->top) {
        JSCoFrame *f = co->top; co->top = f->parent; js_co_frame_free(co, f);
    }
    JS_FreeValue(owner, co->entry); JS_FreeValue(owner, co->this_val);
    JS_FreeValue(owner, co->input); JS_FreeValue(owner, co->yielded);
    js_free(owner, co); JS_FreeContext(owner);
    return 0;
}

static void js_co_free_runtime(JSRuntime *rt)
{
    assert(!rt->co_current);
    for (uint32_t i = 0; i < rt->co_capacity; i++) {
        JSCo *co = rt->co_slots[i].co;
        if (co) JSCoDestroy(co->ctx, co->handle);
    }
    js_free_rt(rt, rt->co_slots); rt->co_slots = NULL; rt->co_capacity = 0;
}

/* Calls and wrappers normalize once. User getters used while constructing an
 * apply list are synchronous boundaries; their side effects are never replayed.
 * A transfer owns all arguments in the newly allocated frame before returning. */
static void js_co_start_call(JSContext *ctx, JSCo *co, JSValueConst fn_in,
    JSValueConst receiver_in, int argc, JSValueConst *argv, JSValue *result)
{
    JSValue fn = js_dup(fn_in), receiver = js_dup(receiver_in);
    JSValue *owned = NULL;
    int owned_count = 0;
    co->transfer = CO_COMPLETE;
    *result = JS_EXCEPTION;
    for (;;) {
        if (js_poll_interrupts(ctx)) goto done;
        if (argc < 0 || argc > JS_MAX_LOCAL_VARS) {
            JS_ThrowRangeError(ctx, "too many coroutine call arguments"); goto done;
        }
        if (!JS_IsObject(fn)) break;
        JSObject *p = JS_VALUE_GET_OBJ(fn);
        JSValue next_fn, next_receiver, *next_args = NULL;
        uint32_t next_count;
        if (p->class_id == JS_CLASS_BOUND_FUNCTION) {
            JSBoundFunction *bf = p->u.bound_function;
            if (bf->argc > JS_MAX_LOCAL_VARS - argc) {
                JS_ThrowRangeError(ctx, "too many bound arguments"); goto done;
            }
            next_count = bf->argc + argc;
            next_args = js_malloc(ctx, max_uint32(next_count, 1) * sizeof(JSValue));
            if (!next_args) goto done;
            for (int i = 0; i < bf->argc; i++) next_args[i] = js_dup(bf->argv[i]);
            for (int i = 0; i < argc; i++) next_args[bf->argc+i] = js_dup(argv[i]);
            next_fn = js_dup(bf->func_obj); next_receiver = js_dup(bf->this_val);
        } else if (p->class_id == JS_CLASS_C_FUNCTION &&
                   p->u.cfunc.cproto == JS_CFUNC_generic &&
                   p->u.cfunc.c_function.generic == js_function_call) {
            next_count = argc ? argc - 1 : 0;
            next_args = js_malloc(ctx, max_uint32(next_count, 1) * sizeof(JSValue));
            if (!next_args) goto done;
            for (uint32_t i = 0; i < next_count; i++) next_args[i] = js_dup(argv[i+1]);
            next_fn = js_dup(receiver);
            next_receiver = argc ? js_dup(argv[0]) : JS_UNDEFINED;
        } else if (p->class_id == JS_CLASS_C_FUNCTION &&
                   p->u.cfunc.cproto == JS_CFUNC_generic_magic &&
                   p->u.cfunc.c_function.generic_magic == js_function_apply &&
                   p->u.cfunc.magic == 0) {
            if (check_function(ctx, receiver)) goto done;
            JSValueConst array = argc > 1 ? argv[1] : JS_UNDEFINED;
            next_count = 0;
            if (!JS_IsUndefined(array) && !JS_IsNull(array)) {
                next_args = build_arg_list(ctx, &next_count, array);
                if (!next_args) goto done;
            }
            next_fn = js_dup(receiver);
            next_receiver = argc ? js_dup(argv[0]) : JS_UNDEFINED;
        } else break;
        JS_FreeValue(ctx, fn); JS_FreeValue(ctx, receiver);
        free_arg_list(ctx, owned, owned_count);
        fn = next_fn; receiver = next_receiver;
        owned = next_args; owned_count = next_count;
        argc = next_count; argv = vc(owned);
    }
    if (js_co_is_js(fn) || (JS_IsObject(fn) &&
            JS_VALUE_GET_OBJ(fn)->class_id == JS_CLASS_CO_C_FUNCTION)) {
        JSCoFrame *f = js_co_frame_new(ctx, co, fn, receiver, argc, argv);
        if (f) { co->top = f; co->transfer = CO_CALL; *result = JS_UNDEFINED; }
    } else if (JS_IsObject(fn) && JS_VALUE_GET_OBJ(fn)->class_id == JS_CLASS_CO_YIELD) {
        co->yielded = argc ? js_dup(argv[0]) : JS_UNDEFINED;
        co->transfer = CO_YIELD; *result = JS_UNDEFINED;
    } else {
        *result = JS_Call(ctx, fn, receiver, argc, argv);
    }
done:
    JS_FreeValue(ctx, fn); JS_FreeValue(ctx, receiver);
    free_arg_list(ctx, owned, owned_count);
}

static JSValue js_co_resume_value(JSContext *ctx, int argc, JSValueConst *argv)
{
    if (!argc) return JS_UNDEFINED;
    if (argc == 1) return js_dup(argv[0]);
    JSValue result = JS_NewArray(ctx);
    if (JS_IsException(result)) return result;
    for (int i = 0; i < argc; i++) {
        if (JS_SetPropertyUint32(ctx, result, i, js_dup(argv[i])) < 0) {
            JS_FreeValue(ctx, result); return JS_EXCEPTION;
        }
    }
    return result;
}

int JSCoResume(JSContext *caller, JSCoHandle handle, int argc,
               JSValueConst *argv, JSCoResult *out)
{
    out->value = JS_UNDEFINED; out->kind = JSCO_THROWN;
    JSCo *co = js_co_lookup(caller, handle);
    if (!co) return -1;
    JSContext *ctx = co->ctx;
    JSRuntime *rt = ctx->rt;
    if (co->state == JSCO_DEAD || co->state == JSCO_RUNNING || co->state == JSCO_NORMAL) {
        JS_ThrowTypeError(caller, "cannot resume dead/running/normal coroutine"); return -1;
    }
    if (argc < 0 || argc > JS_MAX_LOCAL_VARS || (argc && !argv)) {
        JS_ThrowTypeError(caller, "invalid resume arguments"); return -1;
    }
    if (rt->co_resume_depth >= (rt->co_resume_limit ? rt->co_resume_limit : 256) ||
        js_check_stack_overflow(rt, 4096)) {
        JS_ThrowRangeError(caller, "coroutine resume depth limit exceeded"); return -1;
    }
    bool first = co->state == JSCO_NEW;
    if (!first) {
        co->input = js_co_resume_value(ctx, argc, argv);
        if (JS_IsException(co->input)) { co->input = JS_UNDEFINED; return -1; }
    }
    JSStackFrame *host_frame = rt->current_stack_frame;
    JSCo *parent = rt->co_current;
    if (parent) parent->state = JSCO_NORMAL;
    rt->co_current = co; rt->co_resume_depth++;
    co->state = JSCO_RUNNING;
    co->resume_argc = argc; co->resume_argv = argv;
    JSValue value = JS_UNDEFINED;
    /* Resume is an explicit host safe point, even for a short C-only task.
     * Periodic polling within ordinary JS_Call is unchanged. */
    if (rt->interrupt_handler) {
        if (co->root) {
            co->root->sf.prev_frame = host_frame;
            rt->current_stack_frame = &co->top->sf;
        }
        if (__js_poll_interrupts(ctx)) {
            rt->current_stack_frame = host_frame;
            while (co->top) {
                JSCoFrame *f = co->top; co->top = f->parent;
                js_co_frame_free(co, f);
            }
            JS_FreeValue(ctx, co->input); co->input = JS_UNDEFINED;
            value = JS_EXCEPTION; goto completed;
        }
        rt->current_stack_frame = host_frame;
    }
    if (first) {
        js_co_start_call(ctx, co, co->entry, co->this_val, argc, argv, &value);
        if (co->transfer == CO_YIELD) goto yielded;
        if (co->transfer == CO_COMPLETE) goto completed;
    } else if (!co->top) {
        value = co->input; co->input = JS_UNDEFINED; goto completed;
    }
    co->root->sf.prev_frame = host_frame;
    for (;;) {
        co->transfer = CO_COMPLETE;
        value = co->top->c ? js_co_dispatch_c(co) :
            js_co_interpret(ctx, JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED,
                            0, NULL, 0, co);
        rt->current_stack_frame = host_frame;
        if (co->transfer == CO_CALL) continue;
        if (co->transfer == CO_YIELD) goto yielded;
        JSCoFrame *f = co->top; co->top = f->parent;
        js_co_frame_free(co, f);
        JS_FreeValue(ctx, co->input); co->input = JS_UNDEFINED;
        if (!co->top) goto completed;
        co->input = value;
    }
yielded:
    co->state = JSCO_SUSPENDED; out->kind = JSCO_YIELDED;
    out->value = co->yielded; co->yielded = JS_UNDEFINED;
    if (co->root) co->root->sf.prev_frame = NULL;
    goto done;
completed:
    co->state = JSCO_DEAD;
    if (JS_IsException(value)) {
        out->kind = JSCO_THROWN; out->value = JS_GetException(ctx);
    } else {
        out->kind = JSCO_RETURNED; out->value = value;
    }
done:
    co->resume_argc = 0; co->resume_argv = NULL;
    rt->current_stack_frame = host_frame;
    rt->co_current = parent; rt->co_resume_depth--;
    if (parent) parent->state = JSCO_RUNNING;
    return 0;
}
