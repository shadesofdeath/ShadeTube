#pragma once
// Android has no Secret Service: the libsecret calls core/Secret_linux.cpp makes fail as on a desktop without one, so
// secrets use the derived key (its salt in the app's private storage, which the system keeps from other apps).
#include <gio/gio.h>

typedef enum { SECRET_SCHEMA_NONE = 0 } SecretSchemaFlags;
typedef enum { SECRET_SCHEMA_ATTRIBUTE_STRING = 0 } SecretSchemaAttributeType;
typedef struct {
    const gchar* name;
    SecretSchemaAttributeType type;
} SecretSchemaAttribute;
typedef struct {
    const gchar* name;
    SecretSchemaFlags flags;
    SecretSchemaAttribute attributes[32];
} SecretSchema;

#define SECRET_COLLECTION_DEFAULT "default"

inline gchar* secret_password_lookup_sync(const SecretSchema*, GCancellable*, GError** error, ...) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "no Secret Service on Android");
    return nullptr;
}
inline gboolean secret_password_store_sync(const SecretSchema*, const gchar*, const gchar*, const gchar*, GCancellable*,
                                           GError** error, ...) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "no Secret Service on Android");
    return FALSE;
}
inline void secret_password_free(gchar* p) { g_free(p); }
