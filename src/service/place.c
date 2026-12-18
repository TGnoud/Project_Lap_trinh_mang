#include "service/place.h"
#include "service/session.h"

#include <stdio.h>
#include <string.h>

AccountStatus place_read(sqlite3 *db, int64_t session_id, int64_t owner, const char *id,
                         const PlaceFilter *filter, PlaceRow *rows, size_t *count) {
    *count = 0;
    if (id == NULL && (filter == NULL || filter->limit < 1 || filter->limit > PLACE_MAX_LIMIT)) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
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

static AccountStatus finish_place_mutation(sqlite3 *db, const AccountRequest *request,
                                           const char *place_id, int64_t version, const char *op,
                                           const char *change_payload, int change_size,
                                           const char *utc) {
    DbStatus status = place_insert_change(db, request->user_id, place_id, version, op,
                                          change_payload, change_size, utc);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(status));
    }
    const AccountStatus audit = account_audit_success(db, request, utc);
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

static AccountStatus begin_owned_cas(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                                     const char *id, int64_t expected_version, PlaceRow *row,
                                     int64_t *current_version) {
    *current_version = 0;
    if (session_id <= 0 || request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    // Kiểm phiên ngay bên trong BEGIN IMMEDIATE để tránh cửa sổ race với AUTH.LOGOUT.
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        db_rollback(db);
        return account_reject(db, request, session);
    }
    size_t count = 0;
    // Đọc trong BEGIN IMMEDIATE để kiểm tra phiên bản CAS nối tiếp nhau theo owner.
    status = place_select_one(db, request->user_id, id, row, &count);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(status));
    }
    if (count == 0) {
        db_rollback(db);
        return account_reject(db, request, ACCOUNT_NOT_FOUND);
    }
    if (row->version != expected_version) {
        *current_version = row->version;
        db_rollback(db);
        return account_reject(db, request, ACCOUNT_CONFLICT);
    }
    return ACCOUNT_OK;
}

static bool apply_patch(PlaceRow *row, const PlacePatch *patch, const char *utc) {
    if (patch == NULL) {
        return false;
    }
    if (patch->has_name) {
        if (patch->name_size <= 0 || patch->name_size > PLACE_NAME_MAX) {
            return false;
        }
        memcpy(row->name, patch->name, (size_t)patch->name_size + 1);
        row->name_size = patch->name_size;
    }
    if (patch->has_address) {
        if (patch->address_size <= 0 || patch->address_size > PLACE_ADDRESS_MAX) {
            return false;
        }
        memcpy(row->address, patch->address, (size_t)patch->address_size + 1);
        row->address_size = patch->address_size;
    }
    if (patch->has_category) {
        if (!place_valid_category(patch->category)) {
            return false;
        }
        memcpy(row->category, patch->category, sizeof(row->category));
    }
    if (patch->has_note) {
        if (patch->note_size < 0 || patch->note_size > PLACE_NOTE_MAX) {
            return false;
        }
        memcpy(row->note, patch->note, (size_t)patch->note_size + 1);
        row->note_size = patch->note_size;
    }
    ++row->version;
    snprintf(row->updated_at, sizeof(row->updated_at), "%s", utc);
    return true;
}

AccountStatus place_create(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const PlaceRow *row, const char *change_payload, int change_size) {
    if (session_id <= 0 || request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        db_rollback(db);
        return account_reject(db, request, session);
    }
    status = place_insert_own(db, request->user_id, row);
    if (status != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, status == DB_CONSTRAINT ? ACCOUNT_ID_CONFLICT
                                                                    : account_storage_error(status));
    }
    return finish_place_mutation(db, request, row->id, row->version, "CREATE",
                                 change_payload, change_size, row->created_at);
}

AccountStatus place_update(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const char *id, int64_t expected_version, const PlacePatch *patch,
                           const char *utc, PlaceChangeEncoder encode_change, void *encode_context,
                           PlaceRow *updated_out, int64_t *current_version) {
    PlaceRow row;
    const AccountStatus gate = begin_owned_cas(
        db, session_id, request, id, expected_version, &row, current_version);
    if (gate != ACCOUNT_OK) {
        return gate;
    }
    if (!apply_patch(&row, patch, utc)) {
        db_rollback(db);
        return account_reject(db, request, ACCOUNT_INVALID_PAYLOAD);
    }
    const DbStatus write = place_update_cas(db, request->user_id, &row, expected_version);
    if (write != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(write));
    }
    const char *change_payload = NULL;
    int change_size = 0;
    if (!encode_change(&row, &change_payload, &change_size, encode_context)) {
        db_rollback(db);
        return account_reject(db, request, ACCOUNT_INTERNAL_ERROR);
    }
    const AccountStatus result = finish_place_mutation(
        db, request, row.id, row.version, "UPDATE", change_payload, change_size, utc);
    if (result == ACCOUNT_OK && updated_out != NULL) {
        *updated_out = row;
    }
    return result;
}

AccountStatus place_delete(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                           const char *id, int64_t expected_version, const char *utc,
                           int64_t *new_version, int64_t *current_version) {
    PlaceRow row;
    const AccountStatus gate = begin_owned_cas(
        db, session_id, request, id, expected_version, &row, current_version);
    if (gate != ACCOUNT_OK) {
        return gate;
    }
    const int64_t deleted_version = row.version + 1;
    const DbStatus write = place_mark_deleted(
        db, request->user_id, id, expected_version, deleted_version, utc);
    if (write != DB_OK) {
        db_rollback(db);
        return account_reject(db, request, account_storage_error(write));
    }
    const AccountStatus result = finish_place_mutation(
        db, request, id, deleted_version, "DELETE", NULL, 0, utc);
    if (result == ACCOUNT_OK && new_version != NULL) {
        *new_version = deleted_version;
    }
    return result;
}

AccountStatus place_sync(sqlite3 *db, int64_t session_id, int64_t owner, int64_t cursor,
                         int limit, PlaceChangeRow *rows, size_t *count) {
    *count = 0;
    if (limit < 1 || limit > PLACE_MAX_LIMIT) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    const AccountStatus session = session_check(db, session_id, owner);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = place_select_changes(db, owner, cursor, limit, rows, count);
    return status == DB_OK ? ACCOUNT_OK : account_storage_error(status);
}
