// No NVIDIA app-profile service is present on LineageOS.
// Advertise no per-app overrides without calling the KitKat Binder ABI.
int NvCplGetAppProfileSettingString(const char *app, const char *key, char *out, unsigned size) {
    if (out && size) out[0] = 0;
    return 0;
}
int NvCplGetAppProfileSettingInt(void) { return -1; }
int NvCplGetAppProfileSetting3DVStruct(void) { return -1; }
