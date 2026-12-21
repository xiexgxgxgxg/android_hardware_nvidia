// SPDX-License-Identifier: Apache-2.0
// Private ABI glue for the 2013 Broadcom daemon. Use the platform TLS
// client and allocator. Never negotiate SSLv3.
#include <openssl/ssl.h>
#include <openssl/mem.h>

const SSL_METHOD *SSLv3_client_method(void) {
    return TLS_client_method();
}

#undef CRYPTO_malloc
void *CRYPTO_malloc(int size, const char *file, int line) {
    (void)file;
    (void)line;
    return size > 0 ? OPENSSL_malloc((size_t)size) : NULL;
}

// The optional HULA extension expects KitKat Sensor objects. Report an
// empty sensor list so GNSS operates without proprietary motion aiding.
int _ZNK7android13SensorManager13getSensorListEPPKPKNS_6SensorE(
        void *self, const void ***list) {
    (void)self;
    if (list) *list = NULL;
    return 0;
}
