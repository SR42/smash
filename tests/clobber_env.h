// clobber_env.h — what a program that sets its process title does to its
// environment (redis, nginx, postgres: the "setproctitle" idiom), for tests.
//
// Such a program copies every string of `environ` elsewhere, points
// `environ` at the copies, and then writes its title over the original
// block, which lies right behind argv. getenv goes on working, on the
// copies; a pointer that getenv returned BEFORE the move now points into
// the title. smash reads its configuration before main, so every path it
// keeps is such a pointer unless it took a copy (bootstrapEnv, from upstream
// #135: under redis-server the metrics file went to ".tmp.<pid>").
//
// With TEST_CLOBBER_ENV=1 in the environment, clobberEnvIfAsked() does the
// move and overwrites the old strings. Call it first in main().
#pragma once

#include <cstdlib>
#include <cstring>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#endif

inline bool clobberEnvIfAsked() {
    const char* on = getenv("TEST_CLOBBER_ENV");
    if (!on || on[0] != '1') return false;
#if defined(__APPLE__)
    char**& environ = *_NSGetEnviron();
#endif
    size_t n = 0;
    while (environ[n]) ++n;
    char** fresh = static_cast<char**>(malloc((n + 1) * sizeof(char*)));
    if (!fresh) return false;
    for (size_t i = 0; i < n; ++i) {
        fresh[i] = strdup(environ[i]);
        if (!fresh[i]) return false;
    }
    fresh[n] = nullptr;
    char** old = environ;
    environ = fresh;
    // The title, over what was the environment: every old string becomes
    // bytes of it, with no terminator of its own left.
    for (size_t i = 0; i < n; ++i) memset(old[i], 'T', strlen(old[i]));
    return true;
}
