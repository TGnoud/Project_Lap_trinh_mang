#ifndef PLACES_PROTOCOL_ACCOUNT_H
#define PLACES_PROTOCOL_ACCOUNT_H

#include "common/types.h"
#include "protocol/dispatcher.h"

bool protocol_response_fits(struct json_object *id, size_t envelope_size);
bool account_credentials_parse(struct json_object *payload, const char **username,
                               size_t *username_size, const char **password,
                               size_t *password_size);
bool account_resume_parse(struct json_object *payload, const char **token, size_t *token_size);
bool account_empty_payload(struct json_object *payload);

struct json_object *account_profile_response(struct json_object *id, const AccountProfile *profile);
struct json_object *account_session_response(struct json_object *id, const SessionRecord *session,
                                             const char *token);
struct json_object *account_logout_response(struct json_object *id);

#endif
