import path from "node:path";
import { cloudflareTest, readD1Migrations } from "@cloudflare/vitest-plugin";
import { defineConfig } from "vitest/config";

export default defineConfig({
  plugins: [
    cloudflareTest(async () => {
      const migrationsPath = path.join(import.meta.dirname, "migrations");
      const migrations = await readD1Migrations(migrationsPath);

      return {
        wrangler: {
          configPath: "./wrangler.jsonc",
        },
        miniflare: {
          bindings: {
            TEST_MIGRATIONS: migrations,
            JWT_SECRET: "test-jwt-secret-key-minimum-32-bytes-long-namstage",
            EMAIL_HASH_PEPPER: "test-email-hash-pepper-namstage-local",
            GOOGLE_CLIENT_ID: "test-google-client-id.apps.googleusercontent.com",
            GOOGLE_CLIENT_SECRET: "test-google-client-secret",
            RESEND_API_KEY: "",
            TURNSTILE_SECRET_KEY: "test-turnstile-secret",
            TURNSTILE_SITE_KEY: "test-turnstile-site-key",
            REPORT_WEBHOOK_URL: "https://hooks.example.test/namstage-reports",
            AUTH_DEV_MODE: "true",
          },
        },
      };
    }),
  ],
  test: {
    setupFiles: ["./test/apply-migrations.ts"],
  },
});
