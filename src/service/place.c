#include "service/place.h"
#include "service/session.h"

#include <string.h>

bool place_normalize_uuid(const char *text, size_t size, char output[PLACE_UUID_SIZE + 1]) {
    if (size != PLACE_UUID_SIZE) {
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
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strcmp(category, names[i]) == 0) {
            return true;
        }
    }
    return false;
}

bool place_valid_source(const char *source_type) {
    return strcmp(source_type, "OWN") == 0 || strcmp(source_type, "SHARED") == 0;
}

AccountStatus place_read(sqlite3 *db, int64_t session_id, int64_t owner, const char *id,
                         const PlaceFilter *filter, PlaceRow *rows, size_t *count) {
    const AccountStatus session = session_check(db, session_id, owner);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = id != NULL ? place_select_one(db, owner, id, rows, count)
                                       : place_select_page(db, owner, filter, rows, count);
    if (status != DB_OK) {
        return account_storage_error(status);
    }
    return id != NULL && *count == 0 ? ACCOUNT_NOT_FOUND : ACCOUNT_OK;
}
