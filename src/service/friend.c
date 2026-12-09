#include "service/friend.h"
#include "service/session.h"

#include <stdio.h>
#include <string.h>

static AccountStatus abort_request(sqlite3 *db, const AccountRequest *request,
                                   AccountStatus status) {
    db_rollback(db);
    return account_reject(db, request, status);
}

AccountStatus friend_send_request(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                                  const char *recipient_username, const char *utc,
                                  FriendRequestRow *created) {
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        return account_reject(db, request, session);
    }
    DbStatus status = db_begin_immediate(db);
    if (status != DB_OK) {
        return account_reject(db, request, account_storage_error(status));
    }

    AccountProfile recipient;
    bool found = false;
    status = account_find_by_username(db, recipient_username, &recipient, &found);
    if (status != DB_OK) {
        return abort_request(db, request, account_storage_error(status));
    }
    if (!found) {
        return abort_request(db, request, ACCOUNT_NOT_FOUND);
    }
    if (recipient.user_id == request->user_id) {
        return abort_request(db, request, ACCOUNT_INVALID_PAYLOAD);
    }

    const int64_t user_low = request->user_id < recipient.user_id
        ? request->user_id : recipient.user_id;
    const int64_t user_high = request->user_id > recipient.user_id
        ? request->user_id : recipient.user_id;
    bool already_friends = false;
    status = friend_exists(db, user_low, user_high, &already_friends);
    if (status != DB_OK) {
        return abort_request(db, request, account_storage_error(status));
    }
    if (already_friends) {
        return abort_request(db, request, ACCOUNT_ALREADY_FRIENDS);
    }

    AccountProfile sender;
    bool sender_found = false;
    status = account_find(db, request->user_id, &sender, &sender_found);
    if (status != DB_OK || !sender_found) {
        return abort_request(db, request,
                             status != DB_OK ? account_storage_error(status) : ACCOUNT_INTERNAL_ERROR);
    }

    int64_t request_id = 0;
    status = friend_insert_request(db, request->user_id, recipient.user_id,
                                   user_low, user_high, utc, &request_id);
    if (status != DB_OK) {
        return abort_request(db, request, status == DB_CONSTRAINT ? ACCOUNT_REQUEST_PENDING
                                                                  : account_storage_error(status));
    }

    const AccountStatus audit = account_audit_success(db, request, utc);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    status = db_commit(db);
    if (status != DB_OK) {
        return abort_request(db, request, account_storage_error(status));
    }

    *created = (FriendRequestRow){
        .id = request_id,
        .sender_id = sender.user_id,
        .recipient_id = recipient.user_id,
        .status = "PENDING",
    };
    snprintf(created->sender_username, sizeof(created->sender_username), "%s", sender.username);
    snprintf(created->recipient_username, sizeof(created->recipient_username), "%s",
             recipient.username);
    snprintf(created->created_at, sizeof(created->created_at), "%s", utc);
    return ACCOUNT_OK;
}

AccountStatus friend_list_requests(sqlite3 *db, int64_t session_id, int64_t user_id,
                                   FriendDirection direction, int64_t after_id, int limit,
                                   FriendRequestRow *rows, size_t *count) {
    *count = 0;
    const AccountStatus session = session_check(db, session_id, user_id);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = friend_select_requests(db, user_id, direction, after_id, limit,
                                                   rows, count);
    return status == DB_OK ? ACCOUNT_OK : account_storage_error(status);
}
