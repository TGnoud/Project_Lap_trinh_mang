#ifndef PLACES_SERVICE_SESSION_H
#define PLACES_SERVICE_SESSION_H

#include "repository/session.h"
#include "service/account.h"

bool session_token_digest(const char *token, size_t size, unsigned char digest[SESSION_SECRET_SIZE]);
AccountStatus session_state(const SessionRecord *session, const char *utc);
AccountStatus session_check(sqlite3 *db, int64_t session_id, int64_t user_id);
AccountStatus session_login(sqlite3 *db, const AccountRequest *request, const char *username,
                            const char *password, size_t password_size, SessionRecord *session,
                            char token[SESSION_TOKEN_SIZE + 1]);
AccountStatus session_resume(sqlite3 *db, const AccountRequest *request, const unsigned char *digest,
                             SessionRecord *session);
AccountStatus session_logout(sqlite3 *db, const AccountRequest *request, int64_t session_id);

#endif
