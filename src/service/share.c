#include "service/share.h"
#include "repository/friend.h"
#include "repository/place.h"
#include "service/session.h"

#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static AccountStatus abort_share(sqlite3 *db, const AccountRequest *request,
                                 ShareRow *shares, size_t count, AccountStatus status) {
    share_rows_free(shares, count);
    db_rollback(db);
    return account_reject(db, request, status);
}

static AccountStatus check_recipients_are_friends(sqlite3 *db, int64_t sender_id,
                                                  const int64_t *recipient_ids,
                                                  size_t recipient_count) {
    for (size_t i = 0; i < recipient_count; ++i) {
        const int64_t other = recipient_ids[i];
        const int64_t low = sender_id < other ? sender_id : other;
        const int64_t high = sender_id > other ? sender_id : other;
        bool is_friend = false;
        const DbStatus status = friend_exists(db, low, high, &is_friend);
        if (status != DB_OK) {
            return account_storage_error(status);
        }
        if (!is_friend) {
            return ACCOUNT_NOT_FRIENDS;
        }
    }
    return ACCOUNT_OK;
}

static DbStatus build_new_share_row(ShareRow *row, int64_t share_id, int64_t sender_id,
                                    const char *shared_by, int64_t recipient_id,
                                    const char *place_id, int64_t source_version,
                                    const char *snap_json, int snap_size, const char *utc) {
    *row = (ShareRow){
        .id = share_id,
        .sender_id = sender_id,
        .recipient_id = recipient_id,
        .source_version = source_version,
        .snapshot_size = snap_size,
    };
    snprintf(row->shared_by, sizeof(row->shared_by), "%s", shared_by);
    snprintf(row->source_place_id, sizeof(row->source_place_id), "%s", place_id);
    snprintf(row->created_at, sizeof(row->created_at), "%s", utc);
    if (snap_json == NULL || snap_size <= 0) {
        return DB_ERROR;
    }
    row->snapshot_json = malloc((size_t)snap_size + 1);
    if (row->snapshot_json == NULL) {
        return DB_ERROR;
    }
    memcpy(row->snapshot_json, snap_json, (size_t)snap_size);
    row->snapshot_json[snap_size] = '\0';
    return DB_OK;
}

AccountStatus share_tag(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                        const char *place_id, int64_t expected_version,
                        const int64_t *recipient_ids, size_t recipient_count,
                        const char *utc, ShareSnapshotEncoder encode_snapshot,
                        ShareTagReplyEncoder encode_reply, void *encode_context,
                        int64_t *current_version) {
    *current_version = 0;
    if (recipient_ids == NULL || recipient_count == 0 || recipient_count > SHARE_MAX_RECIPIENTS) {
        return account_reject(db, request, ACCOUNT_INVALID_PAYLOAD);
    }
    if (session_id <= 0 || request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        return abort_share(db, request, NULL, 0, session);
    }

    PlaceRow place;
    size_t place_count = 0;
    status = place_select_one(db, request->user_id, place_id, &place, &place_count);
    if (status != DB_OK) {
        return abort_share(db, request, NULL, 0, account_storage_error(status));
    }
    if (place_count == 0) {
        return abort_share(db, request, NULL, 0, ACCOUNT_NOT_FOUND);
    }
    if (place.version != expected_version) {
        *current_version = place.version;
        return abort_share(db, request, NULL, 0, ACCOUNT_CONFLICT);
    }

    const AccountStatus friend_gate = check_recipients_are_friends(
        db, request->user_id, recipient_ids, recipient_count);
    if (friend_gate != ACCOUNT_OK) {
        return abort_share(db, request, NULL, 0, friend_gate);
    }

    AccountProfile sender;
    bool sender_found = false;
    status = account_find(db, request->user_id, &sender, &sender_found);
    if (status != DB_OK || !sender_found) {
        return abort_share(db, request, NULL, 0,
                           status != DB_OK ? account_storage_error(status) : ACCOUNT_INTERNAL_ERROR);
    }

    const char *snap_json = NULL;
    int snap_size = 0;
    if (!encode_snapshot(&place, &snap_json, &snap_size, encode_context)) {
        return abort_share(db, request, NULL, 0, ACCOUNT_INTERNAL_ERROR);
    }

    ShareRow shares[SHARE_MAX_RECIPIENTS] = {0};
    size_t filled = 0;
    for (size_t i = 0; i < recipient_count; ++i) {
        int64_t share_id = 0;
        status = share_insert(db, request->user_id, recipient_ids[i], place_id,
                              place.version, snap_json, snap_size, utc, &share_id);
        if (status == DB_OK) {
            if (build_new_share_row(&shares[i], share_id, request->user_id, sender.username,
                                    recipient_ids[i], place_id, place.version,
                                    snap_json, snap_size, utc) != DB_OK) {
                return abort_share(db, request, shares, filled, ACCOUNT_INTERNAL_ERROR);
            }
            ++filled;
        } else if (status == DB_CONSTRAINT) {
            bool found = false;
            status = share_find_by_source_recipient(
                db, place_id, recipient_ids[i], &shares[i], &found);
            if (status != DB_OK || !found) {
                return abort_share(
                    db, request, shares, filled,
                    status != DB_OK ? account_storage_error(status) : ACCOUNT_INTERNAL_ERROR);
            }
            ++filled;
        } else {
            return abort_share(db, request, shares, filled, account_storage_error(status));
        }
    }

    const AccountStatus reply_status = encode_reply(shares, filled, encode_context);
    share_rows_free(shares, filled);
    if (reply_status != ACCOUNT_OK) {
        return abort_share(db, request, NULL, 0, reply_status);
    }

    const AccountStatus audit = account_audit_success(db, request, utc);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    status = db_commit(db);
    if (status != DB_OK) {
        return abort_share(db, request, NULL, 0, account_storage_error(status));
    }
    return ACCOUNT_OK;
}

static bool generate_uuid_v4(char out[PLACE_UUID_SIZE + 1]) {
    unsigned char raw[16];
    if (RAND_bytes(raw, sizeof(raw)) != 1) {
        return false;
    }
    raw[6] = (unsigned char)((raw[6] & 0x0f) | 0x40);
    raw[8] = (unsigned char)((raw[8] & 0x3f) | 0x80);
    const int n = snprintf(
        out, PLACE_UUID_SIZE + 1,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
        raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14], raw[15]);
    return n == PLACE_UUID_SIZE;
}

AccountStatus share_list_inbox(sqlite3 *db, int64_t session_id, int64_t user_id,
                               bool unacked_only, int64_t after_id, int limit,
                               ShareRow *rows, size_t *count) {
    *count = 0;
    if (limit < 1 || limit > INBOX_MAX_LIMIT) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    const AccountStatus session = session_check(db, session_id, user_id);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = share_select_inbox(db, user_id, unacked_only, after_id, limit,
                                               rows, count);
    return status == DB_OK ? ACCOUNT_OK : account_storage_error(status);
}

AccountStatus share_ack(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                        int64_t event_id, const char *utc) {
    if (event_id < 1) {
        return account_reject(db, request, ACCOUNT_INVALID_PAYLOAD);
    }
    if (session_id <= 0 || request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        return abort_share(db, request, NULL, 0, session);
    }
    bool found = false;
    status = share_mark_acked(db, event_id, request->user_id, utc, &found);
    if (status != DB_OK) {
        return abort_share(db, request, NULL, 0, account_storage_error(status));
    }
    if (!found) {
        return abort_share(db, request, NULL, 0, ACCOUNT_NOT_FOUND);
    }
    const AccountStatus audit = account_audit_success(db, request, utc);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    status = db_commit(db);
    if (status != DB_OK) {
        return abort_share(db, request, NULL, 0, account_storage_error(status));
    }
    return ACCOUNT_OK;
}

AccountStatus share_save(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                         int64_t share_id, const char *utc,
                         ShareSnapshotDecoder decode_snapshot,
                         PlaceChangeEncoder encode_change, void *encode_context,
                         PlaceRow *saved_out) {
    if (share_id < 1 || decode_snapshot == NULL || encode_change == NULL) {
        return account_reject(db, request, ACCOUNT_INVALID_PAYLOAD);
    }
    if (session_id <= 0 || request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        return abort_share(db, request, NULL, 0, session);
    }

    ShareRow share = {0};
    bool share_found = false;
    status = share_find_for_recipient(db, share_id, request->user_id, &share, &share_found);
    if (status != DB_OK) {
        return abort_share(db, request, NULL, 0, account_storage_error(status));
    }
    if (!share_found) {
        return abort_share(db, request, NULL, 0, ACCOUNT_NOT_FOUND);
    }

    PlaceRow row = {0};
    bool copy_found = false;
    bool copy_deleted = false;
    status = place_find_by_share(db, request->user_id, share_id, &row, &copy_found, &copy_deleted);
    if (status != DB_OK) {
        return abort_share(db, request, &share, 1, account_storage_error(status));
    }
    if (copy_found && copy_deleted) {
        return abort_share(db, request, &share, 1, ACCOUNT_GONE);
    }

    const char *change_payload = NULL;
    int change_size = 0;
    if (copy_found) {
        share_rows_free(&share, 1);
        if (!encode_change(&row, &change_payload, &change_size, encode_context)) {
            return abort_share(db, request, NULL, 0, ACCOUNT_INTERNAL_ERROR);
        }
    } else {
        row = (PlaceRow){.version = 1, .source_type = "SHARED", .source_share_id = share.id};
        const bool decoded = decode_snapshot(share.snapshot_json, share.snapshot_size, &row);
        const size_t by_len = strlen(share.shared_by);
        if (!decoded || by_len == 0 || by_len >= sizeof(row.shared_by) || !generate_uuid_v4(row.id)) {
            return abort_share(db, request, &share, 1, ACCOUNT_INTERNAL_ERROR);
        }
        memcpy(row.shared_by, share.shared_by, by_len + 1);
        row.shared_by_size = (int)by_len;
        snprintf(row.created_at, sizeof(row.created_at), "%s", utc);
        snprintf(row.updated_at, sizeof(row.updated_at), "%s", utc);
        share_rows_free(&share, 1);

        if (!encode_change(&row, &change_payload, &change_size, encode_context)) {
            return abort_share(db, request, NULL, 0, ACCOUNT_INTERNAL_ERROR);
        }
        status = place_insert_shared(db, request->user_id, &row);
        if (status != DB_OK) {
            return abort_share(db, request, NULL, 0, account_storage_error(status));
        }
        status = place_insert_change(db, request->user_id, row.id, row.version, "CREATE",
                                     change_payload, change_size, utc);
        if (status != DB_OK) {
            return abort_share(db, request, NULL, 0, account_storage_error(status));
        }
    }

    const AccountStatus audit = account_audit_success(db, request, utc);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    status = db_commit(db);
    if (status != DB_OK) {
        return abort_share(db, request, NULL, 0, account_storage_error(status));
    }
    if (saved_out != NULL) {
        *saved_out = row;
    }
    return ACCOUNT_OK;
}

AccountStatus share_next_unacked_for_push(sqlite3 *db, int64_t session_id, int64_t user_id,
                                          ShareRow *row, bool *found) {
    *found = false;
    const AccountStatus session = session_check(db, session_id, user_id);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = share_select_next_unacked(db, user_id, row, found);
    return status == DB_OK ? ACCOUNT_OK : account_storage_error(status);
}
