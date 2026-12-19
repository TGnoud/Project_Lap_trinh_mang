#include "service/audit.h"

#include <stdio.h>
#include <string.h>

bool audit_action_allowed(const char *action) {
    static const char *const allowed[] = {
        "AUTH.REGISTER", "ACCOUNT.ME", "AUTH.LOGIN", "AUTH.RESUME", "AUTH.LOGOUT",
        "PLACE.LIST", "PLACE.GET", "PLACE.CREATE", "PLACE.UPDATE", "PLACE.DELETE", "SYNC.PULL",
        "FRIEND.REQUEST", "FRIEND.REQUESTS", "FRIEND.RESPOND", "FRIEND.REMOVE", "FRIEND.LIST",
        "SHARE.TAG", "INBOX.LIST", "INBOX.ACK", "SHARE.SAVE",
    };
    if (action == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
        if (strcmp(action, allowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool sanitize_request(const AccountRequest *source, AccountRequest *out) {
    if (source == NULL || !audit_action_allowed(source->action)) {
        return false;
    }
    *out = *source;
    if (source->request_id == NULL || source->request_id_size <= 0) {
        out->request_id = NULL;
        out->request_id_size = 0;
        return true;
    }
    bool safe = source->request_id_size <= AUDIT_REQUEST_ID_MAX;
    for (int i = 0; safe && i < source->request_id_size; ++i) {
        const unsigned char ch = (unsigned char)source->request_id[i];
        if (ch < 0x20 || ch == 0x7f || ch == '{' || ch == '}') {
            safe = false;
        }
    }
    if (!safe) {
        out->request_id = "[REDACTED]";
        out->request_id_size = 10;
    }
    return true;
}

bool account_format_utc(time_t now, char timestamp[ACCOUNT_UTC_SIZE]) {
    struct tm utc;
    return now != (time_t)-1 && gmtime_r(&now, &utc) != NULL &&
           strftime(timestamp, ACCOUNT_UTC_SIZE, "%Y-%m-%dT%H:%M:%SZ", &utc) == ACCOUNT_UTC_SIZE - 1;
}

AccountStatus account_storage_error(DbStatus status) {
    return status == DB_BUSY ? ACCOUNT_DB_BUSY : ACCOUNT_INTERNAL_ERROR;
}

static AccountStatus audit_failure(DbStatus status) {
    fputs("Account audit write failed\n", stderr);
    return account_storage_error(status);
}

AccountStatus account_audit_success(sqlite3 *db, const AccountRequest *request, const char *utc) {
    AccountRequest clean;
    if (!sanitize_request(request, &clean)) {
        return audit_failure(DB_ERROR);
    }
    const DbStatus status = account_insert_audit(db, &clean, utc, account_status_code(ACCOUNT_OK));
    return status == DB_OK ? ACCOUNT_OK : audit_failure(status);
}

AccountStatus account_reject(sqlite3 *db, const AccountRequest *request, AccountStatus status) {
    AccountRequest clean;
    if (!sanitize_request(request, &clean)) {
        return status;
    }
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        fputs("Account audit time unavailable\n", stderr);
    } else {
        const DbStatus audit = account_insert_audit(db, &clean, utc, account_status_code(status));
        if (audit != DB_OK) {
            audit_failure(audit);
        }
    }
    return status;
}
