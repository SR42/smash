/* include/smash/smash.h is a C header: this file must compile as C. */
#include "smash/smash.h"

unsigned long long public_api_c_check(void *p, size_t n) {
    struct SmashStats st;
    struct SmashSafetyStatus ss;
    smash_hint_cold(p, n);
    smash_hint_hot(p, n);
    if (smash_get_stats(&st) != 0 || smash_safety_status(&ss) != 0) return 0;
    return st.compressed_pages + ss.faults;
}
