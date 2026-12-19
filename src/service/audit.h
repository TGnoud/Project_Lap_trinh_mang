#ifndef PLACES_SERVICE_AUDIT_H
#define PLACES_SERVICE_AUDIT_H

#include "repository/account.h"

#include <stdbool.h>
#include <time.h>

#define AUDIT_REQUEST_ID_MAX 128

bool audit_action_allowed(const char *action);
bool account_format_utc(time_t now, char timestamp[ACCOUNT_UTC_SIZE]);
AccountStatus account_storage_error(DbStatus status);
AccountStatus account_audit_success(sqlite3 *db, const AccountRequest *request, const char *utc);
AccountStatus account_reject(sqlite3 *db, const AccountRequest *request, AccountStatus status);

#endif
