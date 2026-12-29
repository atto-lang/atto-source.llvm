// Test-only Node-API binding. Each addon links exactly one AOT guest object.
#define NAPI_VERSION 8
#include <node_api.h>
#include <stdint.h>

extern int64_t atto_durable_transition_v1(int64_t, int64_t, int64_t);

static napi_value transition(napi_env env, napi_callback_info info) {
    napi_value args[4], result;
    size_t argc = 4;
    int64_t words[3];
    if (napi_get_cb_info(env, info, &argc, args, NULL, NULL) != napi_ok || argc != 3)
        goto invalid;
    for (size_t i = 0; i < 3; ++i) {
        bool exact = false;
        if (napi_get_value_bigint_int64(env, args[i], &words[i], &exact) != napi_ok || !exact)
            goto invalid;
    }
    if (napi_create_bigint_int64(env,
            atto_durable_transition_v1(words[0], words[1], words[2]), &result) == napi_ok)
        return result;
invalid:
    napi_throw_type_error(env, NULL, "expected three signed i64 BigInts");
    return NULL;
}

NAPI_MODULE_INIT() {
    napi_value fn;
    if (napi_create_function(env, "transition", NAPI_AUTO_LENGTH, transition, NULL, &fn) != napi_ok)
        return NULL;
    return fn;
}
