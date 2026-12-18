#include "service/friend.h"
#include "service/session.h"

#include <stdio.h>
#include <string.h>

static AccountStatus abort_request(sqlite3 *db, const AccountRequest *request,
                                   AccountStatus status) {
    db_rollback(db);
    return account_reject(db, request, status);
}

static void normalize_pair(int64_t a, int64_t b, int64_t *low, int64_t *high) {
    *low = a < b ? a : b;
    *high = a > b ? a : b;
}

static AccountStatus commit_audited_tx(sqlite3 *db, const AccountRequest *request, const char *utc) {
    const AccountStatus audit = account_audit_success(db, request, utc);
    if (audit != ACCOUNT_OK) {
        db_rollback(db);
        return audit;
    }
    const DbStatus commit = db_commit(db);
    if (commit != DB_OK) {
        return abort_request(db, request, account_storage_error(commit));
    }
    return ACCOUNT_OK;
}

static AccountStatus begin_authenticated_tx(sqlite3 *db, int64_t session_id,
                                            const AccountRequest *request) {
    if (session_id <= 0 || request->user_id <= 0) {
        return account_reject(db, request, ACCOUNT_AUTH_REQUIRED);
    }
    const DbStatus begin = db_begin_immediate(db);
    if (begin != DB_OK) {
        return account_reject(db, request, account_storage_error(begin));
    }
    const AccountStatus session = session_check(db, session_id, request->user_id);
    if (session != ACCOUNT_OK) {
        return abort_request(db, request, session);
    }
    return ACCOUNT_OK;
}

AccountStatus friend_send_request(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                                  const char *recipient_username, const char *utc,
                                  FriendRequestRow *created) {
    const AccountStatus gate = begin_authenticated_tx(db, session_id, request);
    if (gate != ACCOUNT_OK) {
        return gate;
    }
    DbStatus status;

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

    int64_t user_low;
    int64_t user_high;
    normalize_pair(request->user_id, recipient.user_id, &user_low, &user_high);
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

    const AccountStatus result = commit_audited_tx(db, request, utc);
    if (result != ACCOUNT_OK) {
        return result;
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

AccountStatus friend_respond_request(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                                     int64_t friend_request_id, FriendDecision decision,
                                     const char *utc, FriendRequestRow *updated) {
    const AccountStatus gate = begin_authenticated_tx(db, session_id, request);
    if (gate != ACCOUNT_OK) {
        return gate;
    }
    DbStatus status;

    FriendRequestRow row;
    bool found = false;
    status = friend_find_request_for_recipient(db, friend_request_id, request->user_id,
                                               &row, &found);
    if (status != DB_OK) {
        return abort_request(db, request, account_storage_error(status));
    }
    if (!found) {
        return abort_request(db, request, ACCOUNT_NOT_FOUND);
    }
    if (strcmp(row.status, "PENDING") != 0) {
        return abort_request(db, request, ACCOUNT_INVALID_TRANSITION);
    }

    const char *new_status = decision == FRIEND_DECISION_ACCEPT ? "ACCEPTED" : "REJECTED";
    status = friend_update_request_status(db, friend_request_id, request->user_id,
                                          new_status, utc);
    if (status != DB_OK) {
        return abort_request(db, request, account_storage_error(status));
    }
    if (decision == FRIEND_DECISION_ACCEPT) {
        int64_t user_low;
        int64_t user_high;
        normalize_pair(row.sender_id, row.recipient_id, &user_low, &user_high);
        status = friend_insert_friendship(db, user_low, user_high, utc);
        if (status != DB_OK) {
            return abort_request(db, request, account_storage_error(status));
        }
    }

    const AccountStatus result = commit_audited_tx(db, request, utc);
    if (result != ACCOUNT_OK) {
        return result;
    }
    snprintf(row.status, sizeof(row.status), "%s", new_status);
    snprintf(row.responded_at, sizeof(row.responded_at), "%s", utc);
    *updated = row;
    return ACCOUNT_OK;
}

AccountStatus friend_remove(sqlite3 *db, int64_t session_id, const AccountRequest *request,
                            int64_t friend_user_id, const char *utc) {
    const AccountStatus gate = begin_authenticated_tx(db, session_id, request);
    if (gate != ACCOUNT_OK) {
        return gate;
    }
    int64_t user_low;
    int64_t user_high;
    normalize_pair(request->user_id, friend_user_id, &user_low, &user_high);
    const DbStatus status = friend_delete_friendship(db, user_low, user_high);
    if (status != DB_OK) {
        return abort_request(db, request, status == DB_CONSTRAINT ? ACCOUNT_NOT_FRIENDS
                                                                  : account_storage_error(status));
    }
    return commit_audited_tx(db, request, utc);
}

AccountStatus friend_list_requests(sqlite3 *db, int64_t session_id, int64_t user_id,
                                   FriendDirection direction, int64_t after_id, int limit,
                                   FriendRequestRow *rows, size_t *count) {
    *count = 0;
    if (limit < 1 || limit > FRIEND_MAX_LIMIT) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    const AccountStatus session = session_check(db, session_id, user_id);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = friend_select_requests(db, user_id, direction, after_id, limit,
                                                   rows, count);
    return status == DB_OK ? ACCOUNT_OK : account_storage_error(status);
}

AccountStatus friend_list(sqlite3 *db, int64_t session_id, int64_t user_id,
                          int64_t after_id, int limit, FriendRow *rows, size_t *count) {
    *count = 0;
    if (limit < 1 || limit > FRIEND_MAX_LIMIT) {
        return ACCOUNT_INVALID_PAYLOAD;
    }
    const AccountStatus session = session_check(db, session_id, user_id);
    if (session != ACCOUNT_OK) {
        return session;
    }
    const DbStatus status = friend_select_list(db, user_id, after_id, limit, rows, count);
    return status == DB_OK ? ACCOUNT_OK : account_storage_error(status);
}
