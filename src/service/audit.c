#include "service/audit.h"

#include <stdio.h>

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
    const DbStatus status = account_insert_audit(db, request, utc, account_status_code(ACCOUNT_OK));
    return status == DB_OK ? ACCOUNT_OK : audit_failure(status);
}

AccountStatus account_reject(sqlite3 *db, const AccountRequest *request, AccountStatus status) {
    char utc[ACCOUNT_UTC_SIZE];
    if (!account_format_utc(time(NULL), utc)) {
        fputs("Account audit time unavailable\n", stderr);
    } else {
        const DbStatus audit = account_insert_audit(db, request, utc, account_status_code(status));
        if (audit != DB_OK) {
            audit_failure(audit);
        }
    }
    return status;
}
