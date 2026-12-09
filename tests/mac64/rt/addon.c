/* tests/mac64/rt: an N-API module (no headers: the few declarations it uses), built for x86_64 into the Electron test app */
typedef struct napi_env__ *napi_env; typedef struct napi_value__ *napi_value; typedef struct napi_callback_info__ *napi_callback_info;
typedef napi_value (*napi_callback)(napi_env, napi_callback_info);
int napi_create_function(napi_env, const char *, unsigned long, napi_callback, void *, napi_value *);
int napi_set_named_property(napi_env, napi_value, const char *, napi_value);
int napi_create_string_utf8(napi_env, const char *, unsigned long, napi_value *);
static napi_value hello(napi_env env, napi_callback_info info) { napi_value s; napi_create_string_utf8(env, "hello from x86-64 code", (unsigned long)-1, &s); return s; }
napi_value napi_register_module_v1(napi_env env, napi_value exports) {
    napi_value f; napi_create_function(env, "hello", (unsigned long)-1, hello, 0, &f); napi_set_named_property(env, exports, "hello", f); return exports; }
