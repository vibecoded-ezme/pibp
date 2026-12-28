#include "pibp.h"

#include <assert.h>
#include <string.h>

#if PIBP_VERSION_MAJOR != 0
#error "unexpected PIBP_VERSION_MAJOR"
#endif
#if PIBP_VERSION_MINOR != 8
#error "unexpected PIBP_VERSION_MINOR"
#endif
#if PIBP_VERSION_PATCH != 0
#error "unexpected PIBP_VERSION_PATCH"
#endif
#if PIBP_API_VERSION != 1
#error "unexpected PIBP_API_VERSION"
#endif
#if !defined(PIBP_VERSION_STRING)
#error "PIBP_VERSION_STRING missing"
#endif

int
main(void)
{
    assert(strcmp(PIBP_VERSION_STRING, "0.8.0") == 0);
    assert(strcmp(PIBP_VERSION_STRING, pibp_get_version_string()) == 0);
    return 0;
}
