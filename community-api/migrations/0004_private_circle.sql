-- Private Circle (invite-only rig vault) + private rig bundle storage

ALTER TABLE users ADD COLUMN in_private_circle INTEGER NOT NULL DEFAULT 0 CHECK (in_private_circle IN (0, 1));

ALTER TABLE rigs ADD COLUMN visibility TEXT NOT NULL DEFAULT 'public' CHECK (visibility IN ('public', 'private'));
ALTER TABLE rigs ADD COLUMN bundle_key TEXT NOT NULL DEFAULT '';

CREATE INDEX IF NOT EXISTS idx_rigs_visibility_status_created ON rigs (visibility, status, created_at DESC);

CREATE TABLE IF NOT EXISTS circle_invites (
  id TEXT PRIMARY KEY,
  code_hash TEXT NOT NULL UNIQUE,
  created_by TEXT NOT NULL,
  note TEXT NOT NULL DEFAULT '',
  max_uses INTEGER NOT NULL DEFAULT 1,
  uses_count INTEGER NOT NULL DEFAULT 0,
  expires_at INTEGER NOT NULL,
  revoked_at INTEGER,
  created_at INTEGER NOT NULL,
  FOREIGN KEY (created_by) REFERENCES users (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_circle_invites_created_by ON circle_invites (created_by, created_at DESC);
