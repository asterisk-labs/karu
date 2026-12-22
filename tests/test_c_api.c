#include "karu/karu.h"

#include <string.h>

int main(void) {
    if (karu_api_version() != KARU_API_VERSION)
        return 1;
    if (strcmp(karu_status_string(KARU_ERR_CONFIG), "invalid configuration") != 0)
        return 2;

    karu_config* config = NULL;
    karu_client* client = NULL;
    if (karu_config_create_empty(&config) != KARU_OK)
        return 3;
    if (karu_config_set_option(config, "KARU_CONCURRENCY", "4") != KARU_OK)
        return 4;
    if (karu_client_create(config, &client) != KARU_OK)
        return 5;
    if (karu_client_concurrency(client) != 4)
        return 6;
    int match = 0;
    if (karu_client_matches_config(client, config, &match) != KARU_OK || !match)
        return 7;
    if (karu_config_set_option(config, "KARU_CONCURRENCY", "5") != KARU_OK)
        return 8;
    if (karu_client_matches_config(client, config, &match) != KARU_OK || match)
        return 9;

    karu_locator* locator = NULL;
    if (karu_resolve("/vsis3_streaming/bucket/key", &locator) != KARU_ERR_UNSUPPORTED)
        return 10;
    if (karu_resolve("/vsis3/bucket/key", &locator) != KARU_OK)
        return 11;
    if (!karu_locator_is_remote(locator))
        return 12;
    karu_locator_free(locator);
    locator = NULL;
    if (karu_resolve("/vsisource/account/product/key", &locator) != KARU_OK)
        return 13;
    if (strcmp(karu_locator_uri(locator), "/vsisource/account/product/key") != 0)
        return 14;
    karu_locator_free(locator);
    locator = NULL;
    if (karu_resolve("local.bin", &locator) != KARU_OK)
        return 15;
    if (karu_locator_is_remote(locator))
        return 16;
    unsigned char byte = 0;
    karu_req unbounded = {locator, 0, KARU_TO_END, &byte, NULL, NULL};
    karu_batch* batch = NULL;
    if (karu_client_submit(client, &unbounded, 1, &batch) != KARU_ERR_INVALID || batch != NULL)
        return 17;

    karu_submit_options options = KARU_SUBMIT_OPTIONS_INIT;
    options.coalesce_gap = 0;
    if (karu_client_submit_with(client, NULL, 0, &options, &batch) != KARU_OK || batch == NULL)
        return 18;
    karu_done done = {0};
    if (karu_batch_next(batch, &done, 0) != KARU_END)
        return 19;
    karu_batch_free(batch);
    batch = NULL;
    if (karu_client_fetch_with(client, NULL, 0, &options) != KARU_OK)
        return 20;

    options.coalesce_limit = 0;
    if (karu_client_submit_with(client, NULL, 0, &options, &batch) != KARU_ERR_INVALID ||
        batch != NULL)
        return 21;
    options.coalesce_limit = KARU_INHERIT;
    options.coalesce_parts = 0;
    if (karu_client_submit_with(client, NULL, 0, &options, &batch) != KARU_ERR_INVALID ||
        batch != NULL)
        return 22;
    options.coalesce_parts = KARU_INHERIT;
    options.coalesce_amplification = 0;
    if (karu_client_submit_with(client, NULL, 0, &options, &batch) != KARU_ERR_INVALID ||
        batch != NULL)
        return 23;
    options.coalesce_amplification = KARU_INHERIT;
    options.struct_size = offsetof(karu_submit_options, coalesce_limit);
    if (karu_client_submit_with(client, NULL, 0, &options, &batch) != KARU_OK || batch == NULL)
        return 24;
    karu_batch_free(batch);
    batch = NULL;
    options.struct_size = 0;
    if (karu_client_submit_with(client, NULL, 0, &options, &batch) != KARU_ERR_INVALID ||
        batch != NULL)
        return 25;

    // Public entry points reject bad handles and outputs before touching caller
    // memory. These are especially important for language bindings, where a
    // partially constructed handle commonly appears during error unwinding.
    if (karu_config_create(NULL) != KARU_ERR_INVALID)
        return 26;
    if (karu_config_create_empty(NULL) != KARU_ERR_INVALID)
        return 27;
    if (karu_config_set_option(NULL, "KARU_CONCURRENCY", "1") != KARU_ERR_INVALID)
        return 28;
    if (karu_config_set_option(config, NULL, "1") != KARU_ERR_INVALID)
        return 29;
    if (karu_config_set_path_option(NULL, "/vsis3/b", "AWS_REGION", "us-east-1") !=
        KARU_ERR_INVALID)
        return 30;
    if (karu_config_set_path_option(config, NULL, "AWS_REGION", "us-east-1") != KARU_ERR_INVALID)
        return 31;
    if (karu_config_set_path_option(config, "/vsis3/b", NULL, "us-east-1") != KARU_ERR_INVALID)
        return 32;
    if (karu_config_set_credentials_provider(NULL, KARU_CREDENTIALS_AWS, NULL, NULL, NULL) !=
        KARU_ERR_INVALID)
        return 33;
    karu_client* invalid_client = NULL;
    if (karu_client_create(NULL, &invalid_client) != KARU_ERR_INVALID || invalid_client != NULL)
        return 34;
    if (karu_client_create(config, NULL) != KARU_ERR_INVALID)
        return 35;
    if (karu_client_matches_config(NULL, config, &match) != KARU_ERR_INVALID)
        return 36;
    if (karu_client_matches_config(client, NULL, &match) != KARU_ERR_INVALID)
        return 37;
    if (karu_client_matches_config(client, config, NULL) != KARU_ERR_INVALID)
        return 38;
    if (karu_resolve(NULL, &locator) != KARU_ERR_INVALID)
        return 39;
    if (karu_resolve("local.bin", NULL) != KARU_ERR_INVALID)
        return 40;

    uint64_t size = 0;
    if (karu_client_size(NULL, locator, &size) != KARU_ERR_INVALID)
        return 41;
    if (karu_client_size(client, NULL, &size) != KARU_ERR_INVALID)
        return 42;
    if (karu_client_size(client, locator, NULL) != KARU_ERR_INVALID)
        return 43;
    if (karu_client_submit(NULL, NULL, 0, &batch) != KARU_ERR_INVALID)
        return 44;
    if (karu_client_submit(client, NULL, 1, &batch) != KARU_ERR_INVALID)
        return 45;
    if (karu_client_submit(client, NULL, 0, NULL) != KARU_ERR_INVALID)
        return 46;
    if (karu_client_fetch(NULL, NULL, 0) != KARU_ERR_INVALID)
        return 47;
    if (karu_client_fetch(client, NULL, 1) != KARU_ERR_INVALID)
        return 48;
    karu_req missing_buffer = {locator, 0, 1, NULL, NULL, NULL};
    if (karu_client_fetch(client, &missing_buffer, 1) != KARU_ERR_INVALID)
        return 49;
    karu_req split_header = {locator, 0, 1, &byte, NULL, "\"v1\"\r\nX-Injected: 1"};
    if (karu_client_fetch(client, &split_header, 1) != KARU_ERR_INVALID ||
        strstr(karu_last_error(), "invalid ETag") == NULL)
        return 90;
    if (karu_batch_next(NULL, &done, 0) != KARU_ERR_INVALID)
        return 50;
    if (karu_client_submit(client, NULL, 0, &batch) != KARU_OK || batch == NULL)
        return 51;
    if (karu_batch_next(batch, NULL, 0) != KARU_ERR_INVALID)
        return 52;
    karu_batch_free(batch);
    batch = NULL;

    karu_batch_stats stats = KARU_BATCH_STATS_INIT;
    if (karu_client_submit(client, NULL, 0, &batch) != KARU_OK || batch == NULL)
        return 58;
    if (karu_batch_get_stats(batch, &stats) != KARU_OK || stats.transfers != 0 ||
        stats.requested_bytes != 0)
        return 59;
    if (karu_batch_get_stats(NULL, &stats) != KARU_ERR_INVALID ||
        karu_batch_get_stats(batch, NULL) != KARU_ERR_INVALID)
        return 60;
    karu_batch_stats too_small_stats = KARU_BATCH_STATS_INIT;
    too_small_stats.struct_size = sizeof(size_t);
    if (karu_batch_get_stats(batch, &too_small_stats) != KARU_ERR_INVALID)
        return 61;
    karu_batch_free(batch);
    batch = NULL;

    karu_object_info info = KARU_OBJECT_INFO_INIT;
    if (info.struct_size != sizeof(karu_object_info) || info.size != 0 || info.etag[0] != '\0')
        return 53;
    if (karu_client_stat(NULL, locator, &info) != KARU_ERR_INVALID)
        return 54;
    if (karu_client_stat(client, NULL, &info) != KARU_ERR_INVALID)
        return 55;
    if (karu_client_stat(client, locator, NULL) != KARU_ERR_INVALID)
        return 56;
    karu_object_info too_small = KARU_OBJECT_INFO_INIT;
    too_small.struct_size = sizeof(size_t);
    if (karu_client_stat(client, locator, &too_small) != KARU_ERR_INVALID)
        return 57;

    unsigned char ends[4];
    if (karu_client_read_ends(NULL, locator, ends, 4, ends, 4, &info) != KARU_ERR_INVALID)
        return 62;
    if (karu_client_read_ends(client, NULL, ends, 4, ends, 4, &info) != KARU_ERR_INVALID)
        return 63;
    if (karu_client_read_ends(client, locator, ends, 4, ends, 4, NULL) != KARU_ERR_INVALID)
        return 64;
    if (karu_client_read_ends(client, locator, NULL, 4, ends, 4, &info) != KARU_ERR_INVALID)
        return 65;
    if (karu_client_read_ends(client, locator, ends, 4, NULL, 4, &info) != KARU_ERR_INVALID)
        return 66;
    if (karu_client_read_ends(client, locator, ends, KARU_TO_END, ends, 4, &info) !=
        KARU_ERR_INVALID)
        return 67;
    if (karu_client_read_ends(client, locator, ends, 4, ends, 4, &too_small) != KARU_ERR_INVALID)
        return 68;

    karu_download_options download_options = KARU_DOWNLOAD_OPTIONS_INIT;
    karu_download_result download_result = KARU_DOWNLOAD_RESULT_INIT;
    if (download_options.struct_size != sizeof(karu_download_options) ||
        download_options.chunk_size != KARU_DOWNLOAD_CHUNK_SIZE_DEFAULT ||
        download_options.parallelism != KARU_DOWNLOAD_PARALLELISM_DEFAULT ||
        download_result.struct_size != sizeof(karu_download_result))
        return 69;
    if (karu_client_download(NULL, locator, "download.bin", &download_options, &download_result) !=
        KARU_ERR_INVALID)
        return 70;
    if (karu_client_download(client, NULL, "download.bin", &download_options, &download_result) !=
        KARU_ERR_INVALID)
        return 71;
    if (karu_client_download(client, locator, NULL, &download_options, &download_result) !=
        KARU_ERR_INVALID)
        return 72;
    if (karu_client_download(client, locator, "", &download_options, &download_result) !=
        KARU_ERR_INVALID)
        return 73;
    download_options.chunk_size = 0;
    if (karu_client_download(client, locator, "download.bin", &download_options,
                             &download_result) != KARU_ERR_INVALID)
        return 74;
    download_options.chunk_size = KARU_DOWNLOAD_CHUNK_SIZE_DEFAULT;
    download_options.parallelism = 0;
    if (karu_client_download(client, locator, "download.bin", &download_options,
                             &download_result) != KARU_ERR_INVALID)
        return 75;
    download_options.parallelism = KARU_DOWNLOAD_PARALLELISM_DEFAULT;
    download_options.overwrite = 2;
    if (karu_client_download(client, locator, "download.bin", &download_options,
                             &download_result) != KARU_ERR_INVALID)
        return 76;
    download_options.overwrite = 0;
    download_options.struct_size = sizeof(size_t);
    if (karu_client_download(client, locator, "download.bin", &download_options,
                             &download_result) != KARU_ERR_INVALID)
        return 77;
    download_options = (karu_download_options)KARU_DOWNLOAD_OPTIONS_INIT;
    download_result.struct_size = sizeof(size_t);
    if (karu_client_download(client, locator, "download.bin", &download_options,
                             &download_result) != KARU_ERR_INVALID)
        return 78;

    karu_locator_free(locator);
    karu_free(NULL);
    karu_client_free(client);
    karu_config_free(config);
    return 0;
}
