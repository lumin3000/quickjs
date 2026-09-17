/* Explicit C actions. Same MIT license as quickjs.c. */
static void js_co_start_call(JSContext *ctx, JSCo *co, JSValueConst fn,
    JSValueConst receiver, int argc, JSValueConst *argv, JSValue *result);

static JSValue js_co_c_boundary(JSContext *ctx, JSValueConst func,
    JSValueConst receiver, int argc, JSValueConst *argv, int flags)
{
    return JS_ThrowTypeError(ctx, "continuation C function requires coroutine dispatch");
}

static void js_co_c_finalizer(JSRuntime *rt, JSValueConst val)
{
    JSCoCRecord *r = JS_VALUE_GET_OBJ(val)->u.opaque;
    if (r) { JS_FreeContext(r->realm); js_free_rt(rt, r); }
}

static void js_co_c_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func)
{
    JSCoCRecord *r = JS_VALUE_GET_OBJ(val)->u.opaque;
    if (r) mark_func(rt, &r->realm->header);
}

JSValue JSCoNewCFunction(JSContext *ctx, JSCoCFunction *entry,
                         const char *name, int length)
{
    if (!entry || !name || length < 0) return JS_ThrowTypeError(ctx, "invalid C continuation function");
    JSValue fn = JS_NewObjectProtoClass(ctx, ctx->function_proto, JS_CLASS_CO_C_FUNCTION);
    if (JS_IsException(fn)) return fn;
    JSCoCRecord *r = js_malloc(ctx, sizeof(*r));
    if (!r) { JS_FreeValue(ctx, fn); return JS_EXCEPTION; }
    r->realm = JS_DupContext(ctx); r->entry = entry;
    JS_VALUE_GET_OBJ(fn)->u.opaque = r;
    JSValue name_value = JS_NewString(ctx, name);
    if (JS_IsException(name_value)) { JS_FreeValue(ctx, fn); return JS_EXCEPTION; }
    if (JS_DefinePropertyValue(ctx, fn, JS_ATOM_name, name_value,
                               JS_PROP_CONFIGURABLE) < 0 ||
        JS_DefinePropertyValue(ctx, fn, JS_ATOM_length, js_int32(length),
                               JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, fn); return JS_EXCEPTION;
    }
    return fn;
}

JSCoAction JSCoReturn(JSValue owned) { return (JSCoAction){JSCO_ACTION_RETURN, owned}; }
JSCoAction JSCoThrow(JSValue owned) { return (JSCoAction){JSCO_ACTION_THROW, owned}; }
JSCoAction JSCoThrowPending(JSContext *ctx)
{
    if (!JS_HasException(ctx)) JS_ThrowInternalError(ctx, "no pending continuation exception");
    return JSCoThrow(JS_GetException(ctx));
}

static int js_co_check_activation(JSContext *ctx, JSCoActivation *a)
{
    if (!a || a->rt != ctx->rt || !a->active) {
        JS_ThrowTypeError(ctx, "inactive or foreign C continuation activation"); return -1;
    }
    return 0;
}

int JSCoSetSlot(JSContext *ctx, JSCoActivation *a, uint32_t index, JSValueConst value)
{
    if (js_co_check_activation(ctx, a)) return -1;
    if (index >= JS_MAX_LOCAL_VARS) {
        JS_ThrowRangeError(ctx, "too many C continuation slots"); return -1;
    }
    if (index >= a->slot_count) {
        JSValue *slots = js_realloc(ctx, a->slots, ((size_t)index + 1) * sizeof(JSValue));
        if (!slots) return -1;
        for (uint32_t i = a->slot_count; i <= index; i++) slots[i] = JS_UNDEFINED;
        a->slots = slots; a->slot_count = index + 1;
    }
    JSValue copy = js_dup(value);
    JS_FreeValue(ctx, a->slots[index]); a->slots[index] = copy;
    return 0;
}

JSValueConst JSCoGetSlot(JSCoActivation *a, uint32_t index)
{
    return index < a->slot_count ? safe_const(a->slots[index]) : JS_UNDEFINED;
}

int JSCoSetOpaque(JSContext *ctx, JSCoActivation *a, void *opaque, JSCoRelease *release)
{
    if (js_co_check_activation(ctx, a)) return -1;
    if (a->resource_set) {
        JS_ThrowTypeError(ctx, "C continuation resource already owned"); return -1;
    }
    a->resource_set = true; a->opaque = opaque; a->release = release;
    return 0;
}

void *JSCoGetOpaque(JSCoActivation *a) { return a->opaque; }

static int js_co_prepare_action(JSContext *ctx, JSCoActivation *a, JSCoCFunction *next)
{
    if (js_co_check_activation(ctx, a)) return -1;
    if (!next || a->request_set) {
        JS_ThrowTypeError(ctx, "missing continuation or multiple C actions"); return -1;
    }
    return 0;
}

JSCoAction JSCoYield(JSContext *ctx, JSCoActivation *a, JSValue owned, JSCoCFunction *next)
{
    if (js_co_prepare_action(ctx, a, next)) {
        JS_FreeValue(ctx, owned); return JSCoThrowPending(ctx);
    }
    a->request_set = true; a->request_kind = JSCO_ACTION_YIELD; a->next = next;
    return (JSCoAction){JSCO_ACTION_YIELD, owned};
}

static JSCoAction js_co_call_action(JSContext *ctx, JSCoActivation *a,
    JSValueConst fn, JSValueConst receiver, int argc, JSValueConst *argv,
    JSCoCFunction *next, bool protect)
{
    if (js_co_prepare_action(ctx, a, next)) return JSCoThrowPending(ctx);
    if (argc < 0 || argc > JS_MAX_LOCAL_VARS || (argc && !argv)) {
        JS_ThrowTypeError(ctx, "invalid C continuation call arguments"); return JSCoThrowPending(ctx);
    }
    JSValue *copy = NULL;
    if (argc) {
        copy = js_malloc(ctx, (size_t)argc * sizeof(JSValue));
        if (!copy) return JSCoThrowPending(ctx);
        for (int i = 0; i < argc; i++) copy[i] = js_dup(argv[i]);
    }
    a->request_fn = js_dup(fn); a->request_this = js_dup(receiver);
    a->request_argv = copy; a->request_argc = argc;
    a->request_set = true; a->next = next;
    a->request_kind = protect ? JSCO_ACTION_PCALL : JSCO_ACTION_CALL;
    return (JSCoAction){a->request_kind, JS_UNDEFINED};
}

JSCoAction JSCoCall(JSContext *ctx, JSCoActivation *a,
    JSValueConst fn, JSValueConst receiver, int argc, JSValueConst *argv, JSCoCFunction *next)
{
    return js_co_call_action(ctx, a, fn, receiver, argc, argv, next, false);
}

JSCoAction JSCoPCall(JSContext *ctx, JSCoActivation *a,
    JSValueConst fn, JSValueConst receiver, int argc, JSValueConst *argv, JSCoCFunction *next)
{
    return js_co_call_action(ctx, a, fn, receiver, argc, argv, next, true);
}

static void js_co_clear_request(JSContext *ctx, JSCoActivation *a)
{
    JS_FreeValue(ctx, a->request_fn); JS_FreeValue(ctx, a->request_this);
    free_arg_list(ctx, a->request_argv, a->request_argc);
    a->request_fn = a->request_this = JS_UNDEFINED;
    a->request_argv = NULL; a->request_argc = 0; a->request_set = false;
}

static void js_co_free_activation(JSContext *ctx, JSCoActivation *a)
{
    if (a->release) a->release(ctx->rt, a->opaque);
    js_co_clear_request(ctx, a);
    free_arg_list(ctx, a->slots, a->slot_count);
    js_free(ctx, a);
}

static JSValue js_co_dispatch_c(JSCo *co)
{
    JSCoFrame *f = co->top;
    JSCoActivation *a = f->c;
    JSCoCRecord *record = JS_VALUE_GET_OBJ(f->sf.cur_func)->u.opaque;
    JSContext *ctx = record->realm;
    JSRuntime *rt = ctx->rt;
    rt->current_stack_frame = &f->sf;
    JSValue input_value = co->input;
    co->input = JS_UNDEFINED;
    JSCoEvent event = a->event;
    if (event == JSCO_CALL_RETURNED && JS_IsException(input_value)) {
        if (!a->protected_call || JS_IsUncatchableError(rt->current_exception))
            return JS_EXCEPTION;
        input_value = JS_GetException(ctx);
        event = JSCO_CALL_THROWN;
    }
    if (js_poll_interrupts(ctx)) { JS_FreeValue(ctx, input_value); return JS_EXCEPTION; }
    JSCoInput input = { safe_const(f->this_val), safe_const(input_value), 0, NULL };
    if (event == JSCO_INITIAL) { input.argc = f->argc; input.argv = vc(f->sf.arg_buf); }
    else if (event == JSCO_RESUMED) { input.argc = co->resume_argc; input.argv = co->resume_argv; }
    a->active = true;
    JSCoAction action = a->next(ctx, a, event, &input);
    a->active = false;
    JS_FreeValue(ctx, input_value);
    /* A native API error cannot silently coexist with a successful action.
     * Consume it before releasing an unused request, so each resume leaves the
     * shared exception slot clean and owns its error result independently. */
    if (JS_HasException(ctx)) {
        JSValue exception = JS_GetException(ctx);
        JS_FreeValue(ctx, action.value);
        js_co_clear_request(ctx, a);
        action = JSCoThrow(exception);
    }
    bool uses_request = action.kind == JSCO_ACTION_YIELD ||
                        action.kind == JSCO_ACTION_CALL || action.kind == JSCO_ACTION_PCALL;
    if ((unsigned)action.kind > JSCO_ACTION_PCALL || JS_IsException(action.value) ||
        uses_request != a->request_set || (uses_request && action.kind != a->request_kind)) {
        JS_FreeValue(ctx, action.value);
        return JS_ThrowInternalError(ctx, "invalid C continuation action protocol");
    }
    switch (action.kind) {
    case JSCO_ACTION_RETURN: return action.value;
    case JSCO_ACTION_THROW: return JS_Throw(ctx, action.value);
    case JSCO_ACTION_YIELD:
        a->event = JSCO_RESUMED; a->request_set = false;
        co->yielded = action.value; co->transfer = CO_YIELD;
        return JS_UNDEFINED;
    case JSCO_ACTION_CALL:
    case JSCO_ACTION_PCALL: {
        JS_FreeValue(ctx, action.value);
        a->event = JSCO_CALL_RETURNED;
        a->protected_call = action.kind == JSCO_ACTION_PCALL;
        JSValue result;
        js_co_start_call(ctx, co, a->request_fn, a->request_this,
                          a->request_argc, vc(a->request_argv), &result);
        js_co_clear_request(ctx, a);
        if (co->transfer == CO_COMPLETE) {
            co->input = result;
            co->transfer = CO_CALL; /* reenter this continuation via the loop */
        } else if (co->transfer == CO_YIELD) {
            /* A direct call to the built-in yield resumes into CALL_RETURNED. */
            a->event = JSCO_CALL_RETURNED;
        }
        return JS_UNDEFINED;
    }
    }
    abort();
}
