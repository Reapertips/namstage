-- Add creator YouTube and Instagram URLs for profile social icons.
ALTER TABLE users ADD COLUMN youtube_url TEXT NOT NULL DEFAULT '';
ALTER TABLE users ADD COLUMN instagram_url TEXT NOT NULL DEFAULT '';
