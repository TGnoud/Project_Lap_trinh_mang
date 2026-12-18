#ifndef PLACES_COMMON_TYPES_H
#define PLACES_COMMON_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    ACCOUNT_USERNAME_MIN = 3,
    ACCOUNT_USERNAME_MAX = 32,
    ACCOUNT_PASSWORD_MIN = 8,
    ACCOUNT_PASSWORD_MAX = 128,
    ACCOUNT_UTC_SIZE = 21,
    ACCOUNT_SALT_SIZE = 16,
    ACCOUNT_HASH_SIZE = 32,
    ACCOUNT_KDF_ITERATIONS = 600000,
    SESSION_SECRET_SIZE = 32,
    SESSION_TOKEN_SIZE = 2 * SESSION_SECRET_SIZE,
    SESSION_TTL_SECONDS = 24 * 60 * 60,
    PLACE_UUID_SIZE = 36,
    PLACE_DEFAULT_LIMIT = 20,
    PLACE_MAX_LIMIT = 50,
    PLACE_NAME_MAX = 200,
    PLACE_ADDRESS_MAX = 500,
    PLACE_NOTE_MAX = 2000,
    FRIEND_DEFAULT_LIMIT = 20,
    FRIEND_MAX_LIMIT = 50,
    SHARE_MAX_RECIPIENTS = 20,
    INBOX_DEFAULT_LIMIT = 20,
    INBOX_MAX_LIMIT = 50,
};

typedef enum {
    ACCOUNT_OK,
    ACCOUNT_INVALID_PAYLOAD,
    ACCOUNT_AUTH_REQUIRED,
    ACCOUNT_INVALID_STATE,
    ACCOUNT_USER_EXISTS,
    ACCOUNT_NOT_FOUND,
    ACCOUNT_GONE,
    ACCOUNT_ID_CONFLICT,
    ACCOUNT_CONFLICT,
    ACCOUNT_REQUEST_PENDING,
    ACCOUNT_ALREADY_FRIENDS,
    ACCOUNT_INVALID_TRANSITION,
    ACCOUNT_NOT_FRIENDS,
    ACCOUNT_DB_BUSY,
    ACCOUNT_INTERNAL_ERROR,
    ACCOUNT_INVALID_CREDENTIALS,
    ACCOUNT_SESSION_EXPIRED,
    ACCOUNT_SESSION_REVOKED,
    ACCOUNT_RATE_LIMITED,
} AccountStatus;

typedef struct {
    int64_t user_id;
    char username[ACCOUNT_USERNAME_MAX + 1];
    char created_at[ACCOUNT_UTC_SIZE];
} AccountProfile;

typedef struct {
    uint64_t connection_id;
    int64_t user_id;
    const char *request_id;
    int request_id_size;
    const char *action;
} AccountRequest;

typedef struct {
    int64_t user_id;
    int iterations;
    unsigned char salt[ACCOUNT_SALT_SIZE];
    unsigned char hash[ACCOUNT_HASH_SIZE];
} AccountVerifier;

typedef struct {
    int64_t id;
    int64_t user_id;
    char expires_at[ACCOUNT_UTC_SIZE];
    bool revoked;
} SessionRecord;

typedef struct {
    const char *category;
    const char *source_type;
    char after_id[PLACE_UUID_SIZE + 1];
    int limit;
} PlaceFilter;

typedef struct {
    char id[PLACE_UUID_SIZE + 1];
    char name[PLACE_NAME_MAX + 1];
    char address[PLACE_ADDRESS_MAX + 1];
    char category[8];
    char note[PLACE_NOTE_MAX + 1];
    char source_type[7];
    char created_at[40];
    char updated_at[40];
    char shared_by[ACCOUNT_USERNAME_MAX + 1];
    int name_size;
    int address_size;
    int note_size;
    int shared_by_size;
    int64_t version;
    int64_t source_share_id;
} PlaceRow;

typedef struct {
    bool has_name;
    bool has_address;
    bool has_category;
    bool has_note;
    char name[PLACE_NAME_MAX + 1];
    char address[PLACE_ADDRESS_MAX + 1];
    char category[8];
    char note[PLACE_NOTE_MAX + 1];
    int name_size;
    int address_size;
    int note_size;
} PlacePatch;

typedef struct {
    int64_t seq;
    int64_t version;
    char place_id[PLACE_UUID_SIZE + 1];
    char op[8];
    char created_at[40];
    char *payload_json;
    int payload_size;
} PlaceChangeRow;

typedef enum {
    FRIEND_DIR_INCOMING,
    FRIEND_DIR_OUTGOING,
} FriendDirection;

typedef enum {
    FRIEND_DECISION_ACCEPT,
    FRIEND_DECISION_REJECT,
} FriendDecision;

typedef struct {
    int64_t id;
    int64_t sender_id;
    int64_t recipient_id;
    char sender_username[ACCOUNT_USERNAME_MAX + 1];
    char recipient_username[ACCOUNT_USERNAME_MAX + 1];
    char status[16];
    char created_at[40];
    char responded_at[40];
} FriendRequestRow;

typedef struct {
    int64_t user_id;
    char username[ACCOUNT_USERNAME_MAX + 1];
    char created_at[40];
} FriendRow;

typedef struct {
    int64_t id;
    int64_t sender_id;
    int64_t recipient_id;
    int64_t source_version;
    char shared_by[ACCOUNT_USERNAME_MAX + 1];
    char source_place_id[PLACE_UUID_SIZE + 1];
    char created_at[40];
    char acked_at[40];
    char *snapshot_json;
    int snapshot_size;
} ShareRow;

const char *account_status_code(AccountStatus status);
bool account_valid_username(const char *username, size_t size);
bool account_valid_credentials(const char *username, size_t username_size, size_t password_size);
bool place_normalize_uuid(const char *text, size_t size, char output[PLACE_UUID_SIZE + 1]);
bool place_valid_category(const char *category);
bool place_valid_source(const char *source_type);

#endif
