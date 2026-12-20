# NamStage Community API

Cloudflare Worker backend (`api.namstage.com`) and public web pages (`namstage.com/rigs/:slug`, `namstage.com/@:handle`, `namstage.com/terms`) for NamStage Community Rigs.

## Local Development & Verification

```bash
npm install
npm run types
npm run db:migrate:local
npm test
npm run typecheck
npm run dry-run
```

## Required Production Secrets (set via `wrangler secret put`, never commit)

- `JWT_SECRET` (32+ random bytes, HS256 signing key for 15-min access tokens)
- `EMAIL_HASH_PEPPER` (random secret pepper for IP/email hashing)
- `GOOGLE_CLIENT_ID`
- `GOOGLE_CLIENT_SECRET`
- `RESEND_API_KEY` (for 6-digit email verification codes)
- `TURNSTILE_SECRET_KEY` (Cloudflare Turnstile siteverify secret)
- `REPORT_WEBHOOK_URL` (optional alert webhook when a rig reaches 3 reports and auto-hides)

## Public Vars (configured in `wrangler.jsonc`)

- `APP_ORIGIN` (`https://namstage.com`)
- `API_ORIGIN` (`https://api.namstage.com`)
- `EMAIL_FROM` (`NamStage <auth@namstage.com>`)
- `TURNSTILE_SITE_KEY` (public Turnstile widget key)
- `AUTH_DEV_MODE` (`"false"` in production; `"true"` only in local dev/tests)
