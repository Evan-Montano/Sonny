// secretstore.cpp
// Reads credentials without introducing an application-managed copy on disk.

#include "secretstore.hpp"

#include <libsecret/secret.h>
#include <glib.h>
#include <gio/gio.h>
#include <string>

namespace Common {
    namespace {
        // Stable attributes let secret-tool provision entries without storing them in Sonny settings.
        constexpr SecretSchema WebullSchema = {
            "org.freedesktop.Secret.Generic",
            // secret-tool stores entries without a libsecret schema name, so match by attributes only.
            SECRET_SCHEMA_DONT_MATCH_NAME,
            {
                {"application", SECRET_SCHEMA_ATTRIBUTE_STRING},
                {"provider", SECRET_SCHEMA_ATTRIBUTE_STRING},
                {"environment", SECRET_SCHEMA_ATTRIBUTE_STRING},
                {"name", SECRET_SCHEMA_ATTRIBUTE_STRING},
                {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}
            }
        };

        std::string EnvironmentName(SecretEnvironment environment) {
            return environment == SecretEnvironment::Live ? "live" : "sandbox";
        }

        bool ContainsCaseInsensitive(const std::string& text, const std::string& lowercaseNeedle) {
            std::string lowercaseText = text;
            for (char& c : lowercaseText) c = static_cast<char>(g_ascii_tolower(c));
            return lowercaseText.find(lowercaseNeedle) != std::string::npos;
        }

        bool IsLockedError(const GError& error, const std::string& message) {
            return (error.domain == SECRET_ERROR && error.code == SECRET_ERROR_IS_LOCKED) ||
                ContainsCaseInsensitive(message, "locked");
        }

        // No keyring daemon on the session bus, or the connection to it dropped.
        bool IsServiceUnavailableError(const GError& error, const std::string& message) {
            const bool dbusUnavailable = error.domain == G_DBUS_ERROR &&
                (error.code == G_DBUS_ERROR_SERVICE_UNKNOWN ||
                 error.code == G_DBUS_ERROR_NAME_HAS_NO_OWNER ||
                 error.code == G_DBUS_ERROR_NO_REPLY);
            const bool connectionLost = error.domain == G_IO_ERROR &&
                (error.code == G_IO_ERROR_NOT_CONNECTED ||
                 error.code == G_IO_ERROR_CONNECTION_CLOSED);
            return dbusUnavailable || connectionLost ||
                ContainsCaseInsensitive(message, "not available") ||
                ContainsCaseInsensitive(message, "no such interface");
        }

        // Message text is a fallback for backends that report these conditions without the expected error codes.
        SecretError ClassifyLookupError(const GError& error) {
            const std::string message = error.message != nullptr ? error.message : "Secret Service lookup failed";
            if (IsLockedError(error, message)) return SecretError::Locked;
            if (IsServiceUnavailableError(error, message)) return SecretError::ServiceUnavailable;
            return SecretError::LookupFailed;
        }

        std::string DescribeLookupError(const SecretError error) {
            switch (error) {
                case SecretError::Locked:
                    return "Secret Service is locked. Unlock the desktop keyring and retry.";
                case SecretError::ServiceUnavailable:
                    return "Secret Service is unavailable. Start a compatible desktop keyring and retry.";
                default:
                    return "Secret Service lookup failed.";
            }
        }
    }

    SecretResult SecretStore::GetWebullSecret(SecretEnvironment environment, std::string_view name) {
        SecretResult result;
        result.CredentialName = std::string(name);
        GError* error = nullptr;
        gchar* secret = secret_password_lookup_sync(
            &WebullSchema,
            nullptr,
            &error,
            "application", "sonny",
            "provider", "webull",
            "environment", EnvironmentName(environment).c_str(),
            "name", result.CredentialName.c_str(),
            nullptr
        );

        if (error != nullptr) {
            result.Error = ClassifyLookupError(*error);
            result.Detail = DescribeLookupError(result.Error);
            g_error_free(error);
            if (secret != nullptr) secret_password_free(secret);
            return result;
        }

        if (secret == nullptr || *secret == '\0') {
            result.Error = SecretError::Missing;
            result.Detail = "Secret is not provisioned.";
            if (secret != nullptr) secret_password_free(secret);
            return result;
        }

        result.Value.assign(secret);
        result.HasValue = true;
        // secret_password_free wipes the buffer before releasing it.
        secret_password_free(secret);
        return result;
    }
}
