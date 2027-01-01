/* Test-only libva display frontend for FFmpeg with software Vulkan and no DRM
 * node. libva still loads and initializes the regular bc250 driver. */
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <va/va_backend.h>
#include <va/va_drm.h>

/* Libva exports these for its display frontends. */
VADisplayContextP va_newDisplayContext(void);
VADriverContextP va_newDriverContext(VADisplayContextP display);

static void destroy_display(VADisplayContextP display)
{
    free(display->pDriverContext);
    free(display);
}

/* Older libva versions call this unconditionally in vaDisplayIsValid(). */
static int display_is_valid(VADisplayContextP display)
{
    return display->pDriverContext != NULL;
}

#if VA_CHECK_VERSION(1, 20, 0)
static VAStatus get_driver_names(VADisplayContextP display, char **names, unsigned *count)
{
    (void)display;
    if (*count == 0)
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    names[0] = strdup("bc250");
    if (!names[0])
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    *count = 1;
    return VA_STATUS_SUCCESS;
}
#else
static VAStatus get_driver_name(VADisplayContextP display, char **name)
{
    (void)display;
    *name = strdup("bc250");
    return *name ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_ALLOCATION_FAILED;
}
#endif

VADisplay vaGetDisplayDRM(int fd)
{
    struct stat node, null_node;
    if (fstat(fd, &node) != 0 || stat("/dev/null", &null_node) != 0 ||
        !S_ISCHR(node.st_mode) || node.st_rdev != null_node.st_rdev)
        return NULL;

    VADisplayContextP display = va_newDisplayContext();
    if (!display)
        return NULL;
    if (!va_newDriverContext(display)) {
        free(display);
        return NULL;
    }
    display->vaDestroy = destroy_display;
    display->vaIsValid = display_is_valid;
#if VA_CHECK_VERSION(1, 20, 0)
    display->vaGetDriverNames = get_driver_names;
#else
    display->vaGetDriverName = get_driver_name;
#endif
    return display;
}
