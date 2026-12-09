/* in place of Wine's debug channels (LGPL): traces are dropped */
#pragma once
#define WINE_DEFAULT_DEBUG_CHANNEL(x)
#define TRACE(...) ((void)0)
#define WARN(...) ((void)0)
#define FIXME(...) ((void)0)
#define ERR(...) ((void)0)
#define WINE_FIXME(...) ((void)0)
#define WINE_TRACE(...) ((void)0)
#define WINE_WARN(...) ((void)0)
#define WINE_ERR(...) ((void)0)
static inline const char *wine_dbgstr_w(const void *s) { return ""; }
static inline const char *debugstr_w(const void *s) { return ""; }
