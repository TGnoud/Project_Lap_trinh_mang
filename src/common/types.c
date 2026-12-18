#include "common/types.h"

#include <string.h>

const char *account_status_code(AccountStatus status) {
    static const char *const codes[] = {
        [ACCOUNT_OK] = "OK",
        [ACCOUNT_INVALID_PAYLOAD] = "VALIDATION_ERROR",
        [ACCOUNT_AUTH_REQUIRED] = "AUTH_REQUIRED",
        [ACCOUNT_INVALID_STATE] = "INVALID_STATE",
        [ACCOUNT_USER_EXISTS] = "USER_EXISTS",
        [ACCOUNT_NOT_FOUND] = "NOT_FOUND",
        [ACCOUNT_GONE] = "GONE",
        [ACCOUNT_ID_CONFLICT] = "ID_CONFLICT",
        [ACCOUNT_CONFLICT] = "CONFLICT",
        [ACCOUNT_REQUEST_PENDING] = "REQUEST_PENDING",
        [ACCOUNT_ALREADY_FRIENDS] = "ALREADY_FRIENDS",
        [ACCOUNT_INVALID_TRANSITION] = "INVALID_TRANSITION",
        [ACCOUNT_NOT_FRIENDS] = "NOT_FRIENDS",
        [ACCOUNT_DB_BUSY] = "DB_BUSY",
        [ACCOUNT_INTERNAL_ERROR] = "INTERNAL_ERROR",
        [ACCOUNT_INVALID_CREDENTIALS] = "INVALID_CREDENTIALS",
        [ACCOUNT_SESSION_EXPIRED] = "SESSION_EXPIRED",
        [ACCOUNT_SESSION_REVOKED] = "SESSION_REVOKED",
        [ACCOUNT_RATE_LIMITED] = "RATE_LIMITED",
    };
    return status >= ACCOUNT_OK && status <= ACCOUNT_RATE_LIMITED
               ? codes[status]
               : "INTERNAL_ERROR";
}

bool account_valid_username(const char *username, size_t size) {
    if (username == NULL || size < ACCOUNT_USERNAME_MIN || size > ACCOUNT_USERNAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < size; ++i) {
        const char byte = username[i];
        if (!((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '_')) {
            return false;
        }
    }
    return true;
}

bool account_valid_credentials(const char *username, size_t username_size, size_t password_size) {
    return account_valid_username(username, username_size) &&
           password_size >= ACCOUNT_PASSWORD_MIN && password_size <= ACCOUNT_PASSWORD_MAX;
}

bool place_normalize_uuid(const char *text, size_t size, char output[PLACE_UUID_SIZE + 1]) {
    if (text == NULL || size != PLACE_UUID_SIZE) {
        return false;
    }
    for (size_t i = 0; i < size; ++i) {
        char c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else {
            if (c >= 'A' && c <= 'F') {
                c = (char)(c - 'A' + 'a');
            }
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return false;
            }
        }
        output[i] = c;
    }
    output[size] = '\0';
    return true;
}

bool place_valid_category(const char *category) {
    static const char *const names[] = {"FOOD", "COFFEE", "CINEMA", "FASHION", "OTHER"};
    if (category == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strcmp(category, names[i]) == 0) {
            return true;
        }
    }
    return false;
}

bool place_valid_source(const char *source_type) {
    return source_type != NULL &&
           (strcmp(source_type, "OWN") == 0 || strcmp(source_type, "SHARED") == 0);
}
