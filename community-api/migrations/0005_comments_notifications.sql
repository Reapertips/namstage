-- Community Rig Comments (public + private circle) and In-App Notifications

ALTER TABLE rigs ADD COLUMN comments_count INTEGER NOT NULL DEFAULT 0;

CREATE TABLE IF NOT EXISTS rig_comments (
  id TEXT PRIMARY KEY,
  rig_id TEXT NOT NULL,
  author_id TEXT NOT NULL,
  parent_id TEXT,
  body TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'active' CHECK (status IN ('active', 'deleted')),
  created_at INTEGER NOT NULL,
  FOREIGN KEY (rig_id) REFERENCES rigs (id) ON DELETE CASCADE,
  FOREIGN KEY (author_id) REFERENCES users (id) ON DELETE CASCADE,
  FOREIGN KEY (parent_id) REFERENCES rig_comments (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_rig_comments_rig_created
  ON rig_comments (rig_id, status, created_at ASC);
CREATE INDEX IF NOT EXISTS idx_rig_comments_parent
  ON rig_comments (parent_id, status, created_at ASC);
CREATE INDEX IF NOT EXISTS idx_rig_comments_author_created
  ON rig_comments (author_id, created_at DESC);

CREATE TABLE IF NOT EXISTS notifications (
  id TEXT PRIMARY KEY,
  recipient_id TEXT NOT NULL,
  actor_id TEXT NOT NULL,
  type TEXT NOT NULL CHECK (type IN ('comment', 'reply')),
  rig_id TEXT NOT NULL,
  comment_id TEXT NOT NULL,
  read_at INTEGER,
  created_at INTEGER NOT NULL,
  FOREIGN KEY (recipient_id) REFERENCES users (id) ON DELETE CASCADE,
  FOREIGN KEY (actor_id) REFERENCES users (id) ON DELETE CASCADE,
  FOREIGN KEY (rig_id) REFERENCES rigs (id) ON DELETE CASCADE,
  FOREIGN KEY (comment_id) REFERENCES rig_comments (id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_notifications_recipient_created
  ON notifications (recipient_id, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_notifications_recipient_unread
  ON notifications (recipient_id, read_at, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_notifications_comment_id
  ON notifications (comment_id);
