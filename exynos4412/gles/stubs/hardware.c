/* Link-time stand-in for the device's /system/lib/libhardware.so (same
 * soname).  Never installed: the firmware's library is used at run time. */
struct hw_module_t;
int hw_get_module(const char *id, const struct hw_module_t **module)
{
    (void)id; (void)module;
    return -1;
}
