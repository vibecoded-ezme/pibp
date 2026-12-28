#include "pibp.h"

#include <assert.h>
#include <string.h>

int
main(void)
{
    const char *version = pibp_get_version_string();
    assert(version != NULL);
    assert(version[0] != '\0');

    assert(pibp_create_info_struct(NULL) == NULL);
    pibp_destroy_info_struct(NULL, NULL);
    assert(pibp_get_error(NULL) == PIBP_INVALID_ARGUMENT);
    assert(pibp_get_error_message(NULL) != NULL);

    pibp_structp read = pibp_create_read_struct();
    assert(read != NULL);
    assert(pibp_get_error(read) == PIBP_OK);
    assert(pibp_get_error_message(read) != NULL);
    assert(strcmp(pibp_get_error_message(read), "") == 0);

    pibp_infop info1 = pibp_create_info_struct(read);
    pibp_infop info2 = pibp_create_info_struct(read);
    assert(info1 != NULL);
    assert(info2 != NULL);
    assert(info1 != info2);

    pibp_destroy_info_struct(read, &info1);
    assert(info1 == NULL);
    pibp_destroy_info_struct(read, &info1);
    pibp_destroy_read_struct(&read);
    assert(read == NULL);
    pibp_destroy_read_struct(&read);

    pibp_structp write = pibp_create_write_struct();
    assert(write != NULL);
    pibp_infop info = pibp_create_info_struct(write);
    assert(info != NULL);
    pibp_destroy_info_struct(write, &info);
    assert(info == NULL);
    pibp_destroy_write_struct(&write);
    assert(write == NULL);
    pibp_destroy_write_struct(NULL);

    pibp_structp a = pibp_create_read_struct();
    pibp_structp b = pibp_create_write_struct();
    assert(a != NULL);
    assert(b != NULL);
    assert(a != b);
    assert(pibp_create_info_struct(a) != NULL);
    assert(pibp_create_info_struct(b) != NULL);
    pibp_destroy_read_struct(&a);
    assert(b != NULL);
    assert(pibp_get_error(b) == PIBP_OK);
    pibp_destroy_write_struct(&b);
    assert(a == NULL);
    assert(b == NULL);

    return 0;
}
