#include "pibp.h"

#include <assert.h>
#include <string.h>

#if PIBP_VERSION_MAJOR != 0
#error "unexpected PIBP_VERSION_MAJOR"
#endif
#if PIBP_VERSION_MINOR != 8
#error "unexpected PIBP_VERSION_MINOR"
#endif
#if PIBP_VERSION_PATCH != 1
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
    assert(strcmp(PIBP_VERSION_STRING, "0.8.1") == 0);
    assert(strcmp(PIBP_VERSION_STRING, pibp_get_version_string()) == 0);
    assert(pibp_get_api_version() == (uint32_t)PIBP_API_VERSION);
    assert(pibp_get_api_version() ==
           PIBP_API_VERSION_ENCODE(1, 0, 0));
    assert(PIBP_API_VERSION_MAJOR(pibp_get_api_version()) == 1);
    assert(PIBP_API_VERSION_MINOR(pibp_get_api_version()) == 0);
    assert(PIBP_API_VERSION_PATCH(pibp_get_api_version()) == 0);
    return 0;
}
