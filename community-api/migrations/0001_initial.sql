-- NamStage Community Rigs - Initial D1 Schema
-- Zero third-party audio files stored in D1 or R2. Only validated JSON metadata and 640x360 PNG thumbnails.

PRAGMA foreign_keys = ON;

CREATE TABLE IF NOT EXISTS users (
  id TEXT PRIMARY KEY,
  handle TEXT NOT NULL UNIQUE COLLATE NOCASE,
  display_name TEXT NOT NULL,
  email_hash TEXT NOT NULL UNIQUE,
  email TEXT NOT NULL,
  avatar_url TEXT NOT NULL DEFAULT '',
  bio TEXT NOT NULL DEFAULT '',
  website_url TEXT NOT NULL DEFAULT '',
  is_verified INTEGER NOT NULL DEFAULT 0 CHECK (is_verified IN (0, 1)),
  is_admin INTEGER NOT NULL DEFAULT 0 CHECK (is_admin IN (0, 1)),
  is_banned INTEGER NOT NULL DEFAULT 0 CHECK (is_banned IN (0, 1)),
  created_at INTEGER NOT NULL
);

CREATE UNIQUE INDEX IF NOT EXISTS idx_users_handle_lower ON users (lower(handle));

CREATE TABLE IF NOT EXISTS sessions (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL,
  refresh_token_hash TEXT NOT NULL UNIQUE,
  expires_at INTEGER NOT NULL,
  created_at INTEGER NOT NULL,
  revoked_at INTEGER,
  FOREIGN KEY (user_id) REFERENCES users (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_sessions_user_id ON sessions (user_id);

CREATE TABLE IF NOT EXISTS email_codes (
  id TEXT PRIMARY KEY,
  email TEXT NOT NULL,
  code_hash TEXT NOT NULL,
  pkce_challenge TEXT NOT NULL,
  redirect_uri TEXT NOT NULL,
  attempts INTEGER NOT NULL DEFAULT 0,
  ip_hash TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,
  used_at INTEGER
);

CREATE INDEX IF NOT EXISTS idx_email_codes_email_created ON email_codes (email, created_at);
CREATE INDEX IF NOT EXISTS idx_email_codes_ip_created ON email_codes (ip_hash, created_at);

CREATE TABLE IF NOT EXISTS auth_flows (
  id TEXT PRIMARY KEY,
  redirect_uri TEXT NOT NULL,
  code_challenge TEXT NOT NULL,
  state TEXT NOT NULL,
  csrf_hash TEXT NOT NULL,
  oauth_state_hash TEXT,
  verified_email TEXT,
  verified_name TEXT,
  verified_avatar_url TEXT,
  user_id TEXT,
  auth_code_hash TEXT UNIQUE,
  auth_code_expires_at INTEGER,
  created_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,
  used_at INTEGER,
  FOREIGN KEY (user_id) REFERENCES users (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_auth_flows_oauth_state ON auth_flows (oauth_state_hash);

CREATE TABLE IF NOT EXISTS rigs (
  id TEXT PRIMARY KEY,
  slug TEXT NOT NULL UNIQUE,
  author_id TEXT NOT NULL,
  title TEXT NOT NULL,
  category TEXT NOT NULL CHECK (category IN ('dist', 'crunch', 'lead', 'clean', 'special')),
  note TEXT NOT NULL DEFAULT '',
  gear_meta TEXT NOT NULL DEFAULT '',
  preset_json TEXT NOT NULL,
  chain_summary_json TEXT NOT NULL DEFAULT '[]',
  tone3000_refs_json TEXT NOT NULL DEFAULT '[]',
  external_plugins_json TEXT NOT NULL DEFAULT '[]',
  has_external_plugins INTEGER NOT NULL DEFAULT 0 CHECK (has_external_plugins IN (0, 1)),
  board_image_key TEXT NOT NULL DEFAULT '',
  is_featured INTEGER NOT NULL DEFAULT 0 CHECK (is_featured IN (0, 1)),
  status TEXT NOT NULL DEFAULT 'active' CHECK (status IN ('active', 'hidden', 'deleted')),
  downloads_count INTEGER NOT NULL DEFAULT 0,
  favorites_count INTEGER NOT NULL DEFAULT 0,
  reports_count INTEGER NOT NULL DEFAULT 0,
  namstage_min_version TEXT NOT NULL DEFAULT '2.0.0',
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL,
  FOREIGN KEY (author_id) REFERENCES users (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_rigs_status_featured_created ON rigs (status, is_featured DESC, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_rigs_status_cat_created ON rigs (status, category, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_rigs_status_native_created ON rigs (status, has_external_plugins, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_rigs_status_downloads ON rigs (status, downloads_count DESC, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_rigs_status_favorites ON rigs (status, favorites_count DESC, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_rigs_author_created ON rigs (author_id, created_at DESC);

CREATE TABLE IF NOT EXISTS favorites (
  user_id TEXT NOT NULL,
  rig_id TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY (user_id, rig_id),
  FOREIGN KEY (user_id) REFERENCES users (id) ON DELETE CASCADE,
  FOREIGN KEY (rig_id) REFERENCES rigs (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_favorites_rig_id ON favorites (rig_id);
CREATE INDEX IF NOT EXISTS idx_favorites_user_created ON favorites (user_id, created_at DESC);

CREATE TABLE IF NOT EXISTS reports (
  id TEXT PRIMARY KEY,
  rig_id TEXT NOT NULL,
  reporter_key TEXT NOT NULL,
  reason TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  UNIQUE (rig_id, reporter_key),
  FOREIGN KEY (rig_id) REFERENCES rigs (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_reports_rig_id ON reports (rig_id);

CREATE TABLE IF NOT EXISTS download_events (
  rig_id TEXT NOT NULL,
  client_key TEXT NOT NULL,
  bucket_hour INTEGER NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY (rig_id, client_key, bucket_hour),
  FOREIGN KEY (rig_id) REFERENCES rigs (id) ON DELETE CASCADE
);
