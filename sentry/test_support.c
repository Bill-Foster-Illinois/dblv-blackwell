/*
 * What the Sentry tests and the mock GPU share: reading DMTF's sample
 * certificates, and showing that two parties hold the same secret without
 * showing the secret.
 */

#include "test_support.h"

#include <stdio.h>
#include <stdlib.h>

#include <string.h>

#define MAX_REDIRECTS 8

static struct
{
    char name[64];
    char path[512];
} redirects[MAX_REDIRECTS];

bool test_redirect_file(const char *name, const char *path)
{
    int i;

    for (i = 0; i < MAX_REDIRECTS; i++) {
        if (redirects[i].name[0] == '\0' || strcmp(redirects[i].name, name) == 0) {
            if (strlen(name) >= sizeof(redirects[i].name) || strlen(path) >= sizeof(redirects[i].path))
                return false;
            strcpy(redirects[i].name, name);
            strcpy(redirects[i].path, path);
            return true;
        }
    }
    return false;
}

/*
 * libspdm's sample device-secret library reads its sample keys through these
 * three functions, which the program that links it must supply.
 */
bool libspdm_read_input_file(const char *file_name, void **file_data, size_t *file_size)
{
    FILE *file;
    int i;

    for (i = 0; i < MAX_REDIRECTS && redirects[i].name[0] != '\0'; i++) {
        if (strcmp(redirects[i].name, file_name) == 0) {
            file_name = redirects[i].path;
            break;
        }
    }

    file = fopen(file_name, "rb");
    uint8_t *data;
    long length;

    if (file == NULL)
        return false;
    fseek(file, 0, SEEK_END);
    length = ftell(file);
    fseek(file, 0, SEEK_SET);
    data = malloc((size_t)length + 1);
    if (data == NULL || fread(data, 1, (size_t)length, file) != (size_t)length) {
        free(data);
        fclose(file);
        return false;
    }
    fclose(file);
    *file_data = data;
    *file_size = (size_t)length;
    return true;
}

bool libspdm_write_output_file(const char *file_name, const void *file_data, size_t file_size)
{
    (void)file_name;
    (void)file_data;
    (void)file_size;
    return false;       /* the tests write no files */
}

void libspdm_dump_hex_str(const uint8_t *buffer, size_t buffer_size)
{
    (void)buffer;
    (void)buffer_size;  /* and dump no secrets */
}

void test_print_hex(const char *name, const uint8_t *data, size_t size)
{
    size_t i;

    printf("%s ", name);
    for (i = 0; i < size; i++)
        printf("%02x", data[i]);
    printf("\n");
}

static void print_fingerprint(const char *name, const uint8_t key[NV_KEY_SIZE])
{
    uint8_t digest[32];
    int i;

    nv_sha256(key, NV_KEY_SIZE, digest);
    printf("  %-28s fingerprint ", name);
    for (i = 0; i < 8; i++)
        printf("%02x", digest[i]);
    printf("\n");
}

bool test_print_key_fingerprints(const uint8_t export_master_key[NV_KEY_SIZE])
{
    uint8_t key[NV_KEY_SIZE], h2d[NV_KEY_SIZE], d2h[NV_KEY_SIZE];
    nv_channel_seed_t seed;
    char label[32];

    if (!nv_lce_label(label, sizeof(label), 2, NV_HOST_TO_DEVICE, NV_KEY_KERNEL) ||
        !nv_derive_key(export_master_key, label, key))
        return false;
    print_fingerprint(label, key);

    if (!nv_lce_label(label, sizeof(label), 2, NV_DEVICE_TO_HOST, NV_KEY_KERNEL) ||
        !nv_derive_key(export_master_key, label, key))
        return false;
    print_fingerprint(label, key);

    if (!nv_channel_seed_init(&seed, export_master_key) || !nv_channel_keys_next(&seed, h2d, d2h))
        return false;
    print_fingerprint("first channel, host to GPU", h2d);
    print_fingerprint("first channel, GPU to host", d2h);

    nv_wipe(key, sizeof(key));
    nv_wipe(h2d, sizeof(h2d));
    nv_wipe(d2h, sizeof(d2h));
    nv_wipe(&seed, sizeof(seed));
    return true;
}
