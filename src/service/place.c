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

AccountStatus place_create(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const PlaceRow *row, const char *change_payload, int change_size) {
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        return account_reject(db, request, session);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    status = place_insert_own(db, request->user_id, row);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, status == DB_CONSTRAINT ? ACCOUNT_ID_CONFLICT
                                                                    : account_storage_error(status));
    }
    status = place_insert_change(db, request->user_id, row->id, row->version, "CREATE",
                                 change_payload, change_size, row->created_at);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(status));
    }
    const AccountStatus audit = account_audit_success(db, request, row->created_at);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    status = db_commit(db);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(status));
    }
    return ACCOUNT_OK;
}
