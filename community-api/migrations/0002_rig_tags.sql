-- Add structured tags array (up to 3 short tags per rig) for Tone3000-style browsing.
ALTER TABLE rigs ADD COLUMN tags_json TEXT NOT NULL DEFAULT '[]';
