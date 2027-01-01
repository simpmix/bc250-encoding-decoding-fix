/* bc250-encoding-decoding-fix - VA-API config negotiation tests */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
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
    if (entrypoint != VAEntrypointEncSlice) {
        VAConfigAttrib enc[] = {
            { .type = VAConfigAttribEncMaxSlices }, { .type = VAConfigAttribEncMaxRefFrames },
            { .type = VAConfigAttribEncPackedHeaders }, { .type = VAConfigAttribEncQualityRange }
        };
        assert(bc250_GetConfigAttributes(ctx, profile, entrypoint, enc, 4) == VA_STATUS_SUCCESS);
        for (int i = 0; i < 4; i++) assert(enc[i].value == VA_ATTRIB_NOT_SUPPORTED);
    }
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

static void check_config_attrib(VADriverContextP ctx, VAProfile profile,
                                VAEntrypoint entrypoint, VAConfigAttribType type,
                                unsigned int value, VAStatus expected)
{
    VAConfigAttrib attrib = { type, value };
    VAConfigID id = VA_INVALID_ID;
    assert(bc250_CreateConfig(ctx, profile, entrypoint, &attrib, 1, &id) == expected);
    if (expected == VA_STATUS_SUCCESS)
        assert(bc250_DestroyConfig(ctx, id) == VA_STATUS_SUCCESS);
    else
        assert(id == VA_INVALID_ID);
}

static void check_config_attribs(VADriverContextP ctx)
{
    VAConfigID id = VA_INVALID_ID;
    assert(bc250_CreateConfig(ctx, VAProfileHEVCMain10, VAEntrypointVLD,
                              NULL, 0, &id) == VA_STATUS_SUCCESS);
    assert(bc250_DestroyConfig(ctx, id) == VA_STATUS_SUCCESS);
    assert(bc250_CreateConfig(ctx, VAProfileH264Main, VAEntrypointEncSlice,
                              NULL, 1, &id) == VA_STATUS_ERROR_INVALID_PARAMETER);

    check_config_attrib(ctx, VAProfileHEVCMain10, VAEntrypointVLD,
                        VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420_10,
                        VA_STATUS_SUCCESS);
    check_config_attrib(ctx, VAProfileHEVCMain10, VAEntrypointVLD,
                        VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420,
                        VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    check_config_attrib(ctx, VAProfileH264Main, VAEntrypointEncSlice,
                        VAConfigAttribRTFormat, 0,
                        VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    check_config_attrib(ctx, VAProfileNone, VAEntrypointVideoProc,
                        VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10,
                        VA_STATUS_SUCCESS);
    check_config_attrib(ctx, VAProfileNone, VAEntrypointVideoProc,
                        VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV444,
                        VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);

    const unsigned int supported_rc[] = { VA_RC_CBR, VA_RC_VBR, VA_RC_CQP, VA_RC_ICQ };
    const unsigned int unsupported_rc[] = { 0, VA_RC_NONE, VA_RC_CBR | VA_RC_VBR, VA_RC_CBR | VA_RC_MB };
    for (size_t i = 0; i < sizeof(supported_rc) / sizeof(supported_rc[0]); i++)
        check_config_attrib(ctx, VAProfileH264Main, VAEntrypointEncSlice,
                            VAConfigAttribRateControl, supported_rc[i], VA_STATUS_SUCCESS);
    for (size_t i = 0; i < sizeof(unsupported_rc) / sizeof(unsupported_rc[0]); i++)
        check_config_attrib(ctx, VAProfileH264Main, VAEntrypointEncSlice,
                            VAConfigAttribRateControl, unsupported_rc[i],
                            VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);

    VAConfigAttrib rc = { .type = VAConfigAttribRateControl };
    assert(bc250_GetConfigAttributes(ctx, VAProfileHEVCMain10, VAEntrypointVLD,
                                     &rc, 1) == VA_STATUS_SUCCESS);
    assert(rc.value == VA_ATTRIB_NOT_SUPPORTED);
    assert(bc250_GetConfigAttributes(ctx, VAProfileNone, VAEntrypointVideoProc,
                                     &rc, 1) == VA_STATUS_SUCCESS);
    assert(rc.value == VA_ATTRIB_NOT_SUPPORTED);
    check_config_attrib(ctx, VAProfileHEVCMain10, VAEntrypointVLD,
                        VAConfigAttribRateControl, VA_RC_CQP, VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
    check_config_attrib(ctx, VAProfileNone, VAEntrypointVideoProc,
                        VAConfigAttribRateControl, VA_RC_CQP, VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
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
    check_config_attribs(&ctx);

    const char *settings[] = { NULL, "0", "", "invalid", "1" };
    for (size_t i = 0; i < sizeof(settings) / sizeof(*settings); ++i) {
        if (settings[i]) assert(setenv("BC250_EXPERIMENTAL_PROFILES", settings[i], 1) == 0);
        check_unsupported(&ctx, VAProfileAV1Profile0, VAEntrypointVLD,
                          VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
#ifdef BC250_HAVE_JPEG
        if (settings[i] && !strcmp(settings[i], "1")) {
            check_supported(&ctx, VAProfileJPEGBaseline, VAEntrypointVLD);
            check_unsupported(&ctx, VAProfileJPEGBaseline, VAEntrypointEncPicture,
                              VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
        } else
#endif
        {
            check_unsupported(&ctx, VAProfileJPEGBaseline, VAEntrypointVLD,
                              VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        }
#ifdef BC250_HAVE_VPX
        if (settings[i] && !strcmp(settings[i], "1")) {
            check_supported(&ctx, VAProfileVP8Version0_3, VAEntrypointVLD);
            check_supported(&ctx, VAProfileVP9Profile0, VAEntrypointVLD);
            check_unsupported(&ctx, VAProfileVP9Profile0, VAEntrypointEncSlice,
                              VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
            continue;
        }
#endif
        check_unsupported(&ctx, VAProfileVP8Version0_3, VAEntrypointVLD,
                          VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        check_unsupported(&ctx, VAProfileVP9Profile0, VAEntrypointVLD,
                          VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    }

    assert(pthread_mutex_destroy(&data->lock) == 0);
    free(data);
    return 0;
}
