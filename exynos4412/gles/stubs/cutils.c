/* Link-time stand-in for the device's /system/lib/libcutils.so (same
 * soname); only the symbols the GL libraries import are declared.  Never
 * installed: the firmware's real library is loaded at run time. */
int property_get(const char *key, char *value, const char *default_value)
{
    (void)key; (void)value; (void)default_value;
    return 0;
}
