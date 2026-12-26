/* bc250-encoding-decoding-fix - VA-API config negotiation tests */
#include <assert.h>
#include <stdlib.h>
#include "va_backend.h"

static void check_unsupported(VADriverContextP ctx, VAProfile profile,
                              VAEntrypoint entrypoint, VAStatus expected)
{
    VAConfigID id = VA_INVALID_ID;
    VAConfigAttrib attrib = { .type = VAConfigAttribRTFormat };

    assert(bc250_CreateConfig(ctx, profile, entrypoint, &attrib, 1, &id) == expected);
    assert(id == VA_INVALID_ID);
    assert(bc250_GetConfigAttributes(ctx, profile, entrypoint, &attrib, 1) == expected);
    assert(attrib.value == 0);
}

static void check_supported(VADriverContextP ctx, VAProfile profile,
                            VAEntrypoint entrypoint)
{
    VAConfigAttrib attrib = { .type = VAConfigAttribRTFormat };
    VAConfigID id = VA_INVALID_ID;
    assert(bc250_GetConfigAttributes(ctx, profile, entrypoint,
                                     &attrib, 1) == VA_STATUS_SUCCESS);
    assert(attrib.value != VA_ATTRIB_NOT_SUPPORTED);
    assert(bc250_CreateConfig(ctx, profile, entrypoint,
                              &attrib, 1, &id) == VA_STATUS_SUCCESS);
    assert(id != VA_INVALID_ID);
    assert(bc250_DestroyConfig(ctx, id) == VA_STATUS_SUCCESS);
}

static void check_advertised_configs(VADriverContextP ctx)
{
    VAProfile profiles[MAX_PROFILES];
    int num_profiles = 0;
    assert(bc250_QueryConfigProfiles(ctx, profiles, &num_profiles) == VA_STATUS_SUCCESS);
    assert(num_profiles > 0);
    for (int i = 0; i < num_profiles; i++) {
        VAEntrypoint entrypoints[MAX_ENTRYPOINTS];
        int num_entrypoints = 0;
        assert(bc250_QueryConfigEntrypoints(ctx, profiles[i], entrypoints,
                                           &num_entrypoints) == VA_STATUS_SUCCESS);
        assert(num_entrypoints > 0);
        for (int j = 0; j < num_entrypoints; j++)
            check_supported(ctx, profiles[i], entrypoints[j]);
    }
}

int main(void)
{
    /* Config negotiation needs the config table and its lock, but no Vulkan device. */
    bc250_driver_data *data = calloc(1, sizeof(*data));
    assert(data);
    assert(pthread_mutex_init(&data->lock, NULL) == 0);
    struct VADriverContext ctx = { .pDriverData = data };

    assert(unsetenv("BC250_EXPERIMENTAL_PROFILES") == 0);
    check_unsupported(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                      VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    check_unsupported(&ctx, VAProfileH264Main, VAEntrypointVideoProc,
                      VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
    check_unsupported(&ctx, VAProfileNone, VAEntrypointEncSlice,
                      VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
    check_advertised_configs(&ctx);

    const VAProfile experimental[] = { VAProfileVP9Profile0, VAProfileAV1Profile0 };
    for (size_t i = 0; i < sizeof(experimental) / sizeof(experimental[0]); i++)
        check_unsupported(&ctx, experimental[i], VAEntrypointVLD,
                          VA_STATUS_ERROR_UNSUPPORTED_PROFILE);

    assert(setenv("BC250_EXPERIMENTAL_PROFILES", "1", 1) == 0);
    for (size_t i = 0; i < sizeof(experimental) / sizeof(experimental[0]); i++) {
        check_supported(&ctx, experimental[i], VAEntrypointVLD);
        check_unsupported(&ctx, experimental[i], VAEntrypointEncSlice,
                          VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
    }

    assert(pthread_mutex_destroy(&data->lock) == 0);
    free(data);
    return 0;
}
