CREATE TABLE users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT NOT NULL UNIQUE,
    password_salt BLOB NOT NULL,
    password_hash BLOB NOT NULL,
    kdf_algo TEXT NOT NULL DEFAULT 'PBKDF2-HMAC-SHA256',
    kdf_iterations INTEGER NOT NULL CHECK (kdf_iterations > 0),
    created_at TEXT NOT NULL
);

CREATE TABLE sessions (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    token_hash BLOB NOT NULL UNIQUE,
    created_at TEXT NOT NULL,
    expires_at TEXT NOT NULL,
    revoked_at TEXT
);

CREATE INDEX idx_sessions_user_id ON sessions(user_id);

CREATE TABLE places (
    id TEXT PRIMARY KEY,
    owner_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    name TEXT NOT NULL CHECK (length(name) > 0),
    address TEXT NOT NULL CHECK (length(address) > 0),
    category TEXT NOT NULL CHECK (category IN ('FOOD', 'COFFEE', 'CINEMA', 'FASHION', 'OTHER')),
    note TEXT NOT NULL DEFAULT '',
    version INTEGER NOT NULL DEFAULT 1 CHECK (version >= 1),
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    deleted_at TEXT,
    source_type TEXT NOT NULL DEFAULT 'OWN' CHECK (source_type IN ('OWN', 'SHARED')),
    source_share_id INTEGER REFERENCES shares(id),
    shared_by TEXT,
    UNIQUE (owner_id, source_share_id)
);

CREATE INDEX idx_places_owner_id ON places(owner_id, id);

CREATE TABLE friend_requests (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    sender_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    recipient_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    user_low INTEGER NOT NULL,
    user_high INTEGER NOT NULL,
    status TEXT NOT NULL DEFAULT 'PENDING' CHECK (status IN ('PENDING', 'ACCEPTED', 'REJECTED')),
    created_at TEXT NOT NULL,
    responded_at TEXT,
    CHECK (sender_id != recipient_id),
    CHECK (user_low < user_high),
    CHECK (user_low = min(sender_id, recipient_id) AND user_high = max(sender_id, recipient_id))
);

CREATE UNIQUE INDEX idx_friend_requests_pending_pair
    ON friend_requests(user_low, user_high)
    WHERE status = 'PENDING';
CREATE INDEX idx_friend_requests_recipient ON friend_requests(recipient_id, id);
CREATE INDEX idx_friend_requests_sender ON friend_requests(sender_id, id);

CREATE TABLE friendships (
    user_low INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    user_high INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    created_at TEXT NOT NULL,
    PRIMARY KEY (user_low, user_high),
    CHECK (user_low < user_high)
);

CREATE INDEX idx_friendships_high ON friendships(user_high, user_low);

CREATE TABLE shares (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    sender_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    recipient_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    source_place_id TEXT NOT NULL REFERENCES places(id),
    source_version INTEGER NOT NULL CHECK (source_version >= 1),
    snapshot_json TEXT NOT NULL,
    created_at TEXT NOT NULL,
    acked_at TEXT,
    CHECK (sender_id != recipient_id),
    UNIQUE (source_place_id, recipient_id)
);

CREATE INDEX idx_shares_recipient_id ON shares(recipient_id, id);

CREATE TABLE change_log (
    seq INTEGER PRIMARY KEY AUTOINCREMENT,
    owner_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    place_id TEXT NOT NULL REFERENCES places(id),
    version INTEGER NOT NULL CHECK (version >= 1),
    op TEXT NOT NULL CHECK (op IN ('CREATE', 'UPDATE', 'DELETE')),
    payload_json TEXT,
    created_at TEXT NOT NULL
);

CREATE INDEX idx_change_log_owner_seq ON change_log(owner_id, seq);

CREATE TABLE activity_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    created_at TEXT NOT NULL,
    user_id INTEGER REFERENCES users(id) ON DELETE SET NULL,
    request_id TEXT,
    connection_id INTEGER NOT NULL,
    action TEXT NOT NULL,
    result_code TEXT NOT NULL
);

CREATE INDEX idx_activity_log_request_id ON activity_log(request_id);
