import { env, SELF } from "cloudflare:test";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import {
  authUserViaEmail,
  bytesToBase64,
  extractAuthCfg,
  makeFactoryPreset,
  makePkcePair,
  makeValidPng,
  resetDb,
} from "./helpers";

const validPngB64 = bytesToBase64(makeValidPng(640, 360));
const webhookCalls: Array<{ url: string; body: string }> = [];

let originalFetch: typeof globalThis.fetch;

beforeEach(async () => {
  await resetDb();
  webhookCalls.length = 0;
  originalFetch = globalThis.fetch;

  vi.spyOn(globalThis, "fetch").mockImplementation(async (input, init) => {
    const urlStr = typeof input === "string" ? input : input instanceof URL ? input.toString() : input.url;

    if (urlStr === "https://challenges.cloudflare.com/turnstile/v0/siteverify") {
      const form = init?.body as URLSearchParams | undefined;
      const tok = form?.get("response") ?? "";
      return Response.json({ success: tok !== "bad-turnstile" });
    }
    if (urlStr === "https://oauth2.googleapis.com/token") {
      return Response.json({ access_token: "mock-google-access-token" });
    }
    if (urlStr === "https://openidconnect.googleapis.com/v1/userinfo") {
      return Response.json({
        email: "googleuser@example.com",
        email_verified: true,
        name: "Google Guitarist",
        picture: "https://example.com/avatar.png",
      });
    }
    if (urlStr.startsWith("https://hooks.example.test/")) {
      const bodyStr = typeof init?.body === "string" ? init.body : "";
      webhookCalls.push({ url: urlStr, body: bodyStr });
      return new Response("ok", { status: 200 });
    }
    return originalFetch(input, init);
  });
});

afterEach(() => {
  vi.restoreAllMocks();
});

describe("health & cors", () => {
  it("returns ok health and handles CORS preflight", async () => {
    const res = await SELF.fetch("https://api.namstage.com/v1/health");
    expect(res.status).toBe(200);
    expect(await res.json()).toEqual({ ok: true, service: "namstage-community-api" });

    const pre = await SELF.fetch("https://api.namstage.com/v1/rigs", { method: "OPTIONS" });
    expect(pre.status).toBe(204);
    expect(pre.headers.get("Access-Control-Allow-Origin")).toBe("*");
  });
});

describe("passwordless auth (PKCE loopback + Google + 6-digit email code)", () => {
  it("rejects non-loopback redirect_uri and invalid PKCE challenge", async () => {
    const { challenge } = await makePkcePair();
    const badRedirect = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent("https://evil.example/callback")}&code_challenge=${challenge}&state=abc`,
    );
    expect(badRedirect.status).toBe(400);

    const badChallenge = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent("http://127.0.0.1:45678/callback")}&code_challenge=short&state=abc`,
    );
    expect(badChallenge.status).toBe(400);
  });

  it("blocks email code send when Turnstile fails", async () => {
    const { challenge } = await makePkcePair();
    const startRes = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent("http://127.0.0.1:45678/callback")}&code_challenge=${challenge}&state=s1`,
    );
    const html = await startRes.text();
    expect(html).not.toContain("\u2014"); // no em dashes
    expect(startRes.headers.get("Content-Security-Policy")).toContain("frame-ancestors 'none'");
    const cfg = extractAuthCfg(html);

    const res = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "player@example.com",
        turnstile_token: "bad-turnstile",
      }),
    });
    expect(res.status).toBe(403);
  });

  it("completes full email PKCE signup, rejects wrong verifier, replays, rotates refresh token, and updates /v1/me", async () => {
    const { verifier, challenge } = await makePkcePair();
    const redirectUri = "http://127.0.0.1:45001/callback";
    const startRes = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent(redirectUri)}&code_challenge=${challenge}&code_challenge_method=S256&state=nonce42`,
    );
    const cfg = extractAuthCfg(await startRes.text());

    const sendRes = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
      method: "POST",
      headers: { "Content-Type": "application/json", "CF-Connecting-IP": "198.51.100.1" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "alex@example.com",
        turnstile_token: "ok",
      }),
    });
    expect(sendRes.status).toBe(200);
    const { dev_code } = (await sendRes.json()) as { dev_code: string };
    expect(dev_code).toMatch(/^\d{6}$/);

    const verifyRes = await SELF.fetch("https://api.namstage.com/v1/auth/email/verify", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "alex@example.com",
        code: dev_code,
      }),
    });
    expect(verifyRes.status).toBe(200);
    const verifyData = (await verifyRes.json()) as { status: string };
    expect(verifyData.status).toBe("needs_handle");

    // Reserved handle rejected
    const badHandle = await SELF.fetch("https://api.namstage.com/v1/auth/handle", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        handle: "admin",
      }),
    });
    expect(badHandle.status).toBe(400);

    // Valid handle completes flow
    const okHandle = await SELF.fetch("https://api.namstage.com/v1/auth/handle", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        handle: "alex-tone",
      }),
    });
    expect(okHandle.status).toBe(200);
    const { redirect_url } = (await okHandle.json()) as { redirect_url: string };
    const u = new URL(redirect_url);
    expect(u.origin + u.pathname).toBe(redirectUri);
    expect(u.searchParams.get("state")).toBe("nonce42");
    const code = u.searchParams.get("code") ?? "";
    expect(code.length).toBeGreaterThan(20);

    // Wrong PKCE verifier rejected
    const badExchange = await SELF.fetch("https://api.namstage.com/v1/auth/token", {
      method: "POST",
      headers: { "Content-Type": "application/x-www-form-urlencoded" },
      body: new URLSearchParams({
        code,
        code_verifier: "x".repeat(64),
        redirect_uri: redirectUri,
      }),
    });
    expect(badExchange.status).toBe(400);

    // Valid form-urlencoded PKCE exchange succeeds (matching Tone3000Client convention)
    const tokRes = await SELF.fetch("https://api.namstage.com/v1/auth/token", {
      method: "POST",
      headers: { "Content-Type": "application/x-www-form-urlencoded" },
      body: new URLSearchParams({
        code,
        code_verifier: verifier,
        redirect_uri: redirectUri,
      }),
    });
    expect(tokRes.status).toBe(200);
    const tokens = (await tokRes.json()) as {
      access_token: string;
      refresh_token: string;
      expires_in: number;
      user: { handle: string };
    };
    expect(tokens.expires_in).toBe(900);
    expect(tokens.user.handle).toBe("alex-tone");

    // Replay of consumed code rejected
    const replay = await SELF.fetch("https://api.namstage.com/v1/auth/token", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ code, code_verifier: verifier }),
    });
    expect(replay.status).toBe(400);

    // PATCH /v1/me updates bio + display_name + website
    const patchRes = await SELF.fetch("https://api.namstage.com/v1/me", {
      method: "PATCH",
      headers: {
        Authorization: `Bearer ${tokens.access_token}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        display_name: "Alex Guitar",
        bio: "High gain tones and ambient delays.",
        website_url: "https://reapertips.com",
      }),
    });
    expect(patchRes.status).toBe(200);
    const patched = (await patchRes.json()) as { user: { bio: string; display_name: string } };
    expect(patched.user.display_name).toBe("Alex Guitar");

    // Rotate refresh token
    const rotRes = await SELF.fetch("https://api.namstage.com/v1/auth/refresh", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ refresh_token: tokens.refresh_token }),
    });
    expect(rotRes.status).toBe(200);
    const rotated = (await rotRes.json()) as { refresh_token: string; access_token: string };
    expect(rotated.refresh_token).not.toBe(tokens.refresh_token);

    // Old refresh token rejected
    const oldRefresh = await SELF.fetch("https://api.namstage.com/v1/auth/refresh", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ refresh_token: tokens.refresh_token }),
    });
    expect(oldRefresh.status).toBe(401);

    // Logout revokes new refresh token
    const logoutRes = await SELF.fetch("https://api.namstage.com/v1/auth/logout", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ refresh_token: rotated.refresh_token }),
    });
    expect(logoutRes.status).toBe(200);
    const afterLogout = await SELF.fetch("https://api.namstage.com/v1/auth/refresh", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ refresh_token: rotated.refresh_token }),
    });
    expect(afterLogout.status).toBe(401);
  });

  it("enforces email code expiry, 5-attempt lockout, and 5/hour rate limit", async () => {
    const { challenge } = await makePkcePair();
    const redirectUri = "http://127.0.0.1:45002/callback";
    const startRes = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent(redirectUri)}&code_challenge=${challenge}&state=st1`,
    );
    const cfg = extractAuthCfg(await startRes.text());

    const sendRes = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
      method: "POST",
      headers: { "Content-Type": "application/json", "CF-Connecting-IP": "198.51.100.2" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "lockout@example.com",
        turnstile_token: "ok",
      }),
    });
    const { dev_code } = (await sendRes.json()) as { dev_code: string };
    const wrongCode = dev_code === "000000" ? "999999" : "000000";

    for (let i = 1; i <= 4; i++) {
      const r = await SELF.fetch("https://api.namstage.com/v1/auth/email/verify", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          flow_id: cfg.flowId,
          csrf_token: cfg.csrfToken,
          email: "lockout@example.com",
          code: wrongCode,
        }),
      });
      expect(r.status).toBe(400);
      const data = (await r.json()) as { attempts_remaining: number };
      expect(data.attempts_remaining).toBe(5 - i);
    }

    // 5th bad attempt locks out
    const fifth = await SELF.fetch("https://api.namstage.com/v1/auth/email/verify", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "lockout@example.com",
        code: wrongCode,
      }),
    });
    expect(fifth.status).toBe(429);

    // Even right code fails after lockout
    const afterLock = await SELF.fetch("https://api.namstage.com/v1/auth/email/verify", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "lockout@example.com",
        code: dev_code,
      }),
    });
    expect(afterLock.status).toBe(429);

    // Send 4 more codes (total 5) then verify 6th is rate limited
    for (let i = 0; i < 4; i++) {
      const r = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
        method: "POST",
        headers: { "Content-Type": "application/json", "CF-Connecting-IP": "198.51.100.2" },
        body: JSON.stringify({
          flow_id: cfg.flowId,
          csrf_token: cfg.csrfToken,
          email: "lockout@example.com",
          turnstile_token: "ok",
        }),
      });
      expect(r.status).toBe(200);
    }
    const sixth = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
      method: "POST",
      headers: { "Content-Type": "application/json", "CF-Connecting-IP": "198.51.100.2" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "lockout@example.com",
        turnstile_token: "ok",
      }),
    });
    expect(sixth.status).toBe(429);

    // Verify expired code rejection using another IP
    const expSend = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
      method: "POST",
      headers: { "Content-Type": "application/json", "CF-Connecting-IP": "198.51.100.3" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "expired@example.com",
        turnstile_token: "ok",
      }),
    });
    const expData = (await expSend.json()) as { dev_code: string };
    await env.DB.prepare("UPDATE email_codes SET expires_at = ? WHERE email = ?")
      .bind(Math.floor(Date.now() / 1000) - 10, "expired@example.com")
      .run();
    const expVerify = await SELF.fetch("https://api.namstage.com/v1/auth/email/verify", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        email: "expired@example.com",
        code: expData.dev_code,
      }),
    });
    expect(expVerify.status).toBe(400);
    expect(((await expVerify.json()) as { error: string }).error).toBe("code_expired");
  });

  it("supports Google OAuth passwordless flow for new and returning users", async () => {
    const { verifier, challenge } = await makePkcePair();
    const redirectUri = "http://127.0.0.1:45009/callback";
    const startRes = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent(redirectUri)}&code_challenge=${challenge}&state=g1`,
    );
    const cfg = extractAuthCfg(await startRes.text());

    const gStart = await SELF.fetch(
      `https://api.namstage.com/v1/auth/google?flow=${encodeURIComponent(cfg.flowId)}`,
      { redirect: "manual" },
    );
    expect(gStart.status).toBe(302);
    const googleUrl = new URL(gStart.headers.get("Location") ?? "");
    expect(googleUrl.origin).toBe("https://accounts.google.com");
    const oauthState = googleUrl.searchParams.get("state") ?? "";

    const gCb = await SELF.fetch(
      `https://api.namstage.com/v1/auth/google/callback?code=mock-g-code&state=${encodeURIComponent(oauthState)}`,
    );
    expect(gCb.status).toBe(200);
    const cbCfg = extractAuthCfg(await gCb.text());
    expect(cbCfg.initialStep).toBe("handle");

    const finishRes = await SELF.fetch("https://api.namstage.com/v1/auth/handle", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cbCfg.flowId,
        csrf_token: cbCfg.csrfToken,
        handle: "g-shredder",
      }),
    });
    expect(finishRes.status).toBe(200);
    const { redirect_url } = (await finishRes.json()) as { redirect_url: string };
    const code = new URL(redirect_url).searchParams.get("code") ?? "";
    const tokRes = await SELF.fetch("https://api.namstage.com/v1/auth/token", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ code, code_verifier: verifier }),
    });
    expect(tokRes.status).toBe(200);
    const tokData = (await tokRes.json()) as { user: { handle: string } };
    expect(tokData.user.handle).toBe("g-shredder");

    // Returning Google user redirects directly to loopback callback without handle step
    const pair2 = await makePkcePair();
    const start2 = await SELF.fetch(
      `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent(redirectUri)}&code_challenge=${pair2.challenge}&state=g2`,
    );
    const cfg2 = extractAuthCfg(await start2.text());
    const gStart2 = await SELF.fetch(
      `https://api.namstage.com/v1/auth/google?flow=${encodeURIComponent(cfg2.flowId)}`,
      { redirect: "manual" },
    );
    const state2 = new URL(gStart2.headers.get("Location") ?? "").searchParams.get("state") ?? "";
    const gCb2 = await SELF.fetch(
      `https://api.namstage.com/v1/auth/google/callback?code=mock-g-code-2&state=${encodeURIComponent(state2)}`,
      { redirect: "manual" },
    );
    expect(gCb2.status).toBe(302);
    expect(gCb2.headers.get("Location") ?? "").toContain("http://127.0.0.1:45009/callback?code=");
  });
});

describe("strict asset copyright gate & PNG validation", () => {
  it("rejects local custom .nam, .wav, chain_b, scene, ext_fx.path, unmapped t3k://, and sneaky paths", async () => {
    const user = await authUserViaEmail("guard@example.com", "guard");

    const badCases: Array<{ name: string; preset: Record<string, unknown>; expectedFile?: string; expectedCode: string }> = [
      {
        name: "macOS absolute .nam path",
        preset: makeFactoryPreset({ nam_model_path: "/Users/alex/Downloads/PaidCapture.nam" }),
        expectedFile: "PaidCapture.nam",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "Windows .wav IR path",
        preset: makeFactoryPreset({ cab_a_ir_path: "C:\\Users\\alex\\IRs\\OwnhammerV30.wav" }),
        expectedFile: "OwnhammerV30.wav",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "home-relative custom_path inside chain slot",
        preset: makeFactoryPreset({
          chain: [{ type: "nam_pedal", enabled: true, custom_path: "~/Music/MyDrive.nam" }],
        }),
        expectedFile: "MyDrive.nam",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "local path inside chain_b",
        preset: makeFactoryPreset({
          dual_enabled: true,
          chain_b: [{ type: "cab", enabled: true, custom_path: "/tmp/secret_ir.wav" }],
        }),
        expectedFile: "secret_ir.wav",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "local path inside scene slot",
        preset: makeFactoryPreset({
          scenes: [
            {
              populated: true,
              name: "Lead",
              custom_amp_nam_path: "/Users/alex/amps/SecretLead.nam",
            },
          ],
        }),
        expectedFile: "SecretLead.nam",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "machine-local ext_fx.path",
        preset: makeFactoryPreset({
          chain: [
            {
              type: "ext_fx",
              enabled: true,
              ext_fx: {
                format: "vst3",
                name: "Valhalla VintageVerb",
                vendor: "Valhalla DSP",
                uid: "VVV-001",
                path: "/Library/Audio/Plug-Ins/VST3/ValhallaVintageVerb.vst3",
                state_b64: "",
              },
            },
          ],
        }),
        expectedFile: "ValhallaVintageVerb.vst3",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "unmapped t3k:// reference",
        preset: makeFactoryPreset({ nam_model_path: "t3k://99999/v1" }),
        expectedCode: "unmapped_tone3000_ref",
      },
      {
        name: "sneaky local filename in metadata string",
        preset: makeFactoryPreset({
          preset_meta: { name: "/Users/alex/rips/stolen_amp.nam" },
        }),
        expectedFile: "stolen_amp.nam",
        expectedCode: "blocked_custom_asset",
      },
      {
        name: "unknown top-level key",
        preset: makeFactoryPreset({ rogue_field: "hello" }),
        expectedCode: "invalid_preset_schema",
      },
      {
        name: "oversized ext_fx.state_b64",
        preset: makeFactoryPreset({
          chain: [
            {
              type: "ext_fx",
              enabled: true,
              ext_fx: {
                format: "vst3",
                name: "HugeSynth",
                vendor: "Vendor",
                uid: "HUGE-1",
                path: "",
                state_b64: "A".repeat(65 * 1024),
              },
            },
          ],
        }),
        expectedCode: "invalid_preset_schema",
      },
    ];

    for (const tc of badCases) {
      const res = await SELF.fetch("https://api.namstage.com/v1/rigs", {
        method: "POST",
        headers: {
          Authorization: `Bearer ${user.accessToken}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          title: `Bad Rig ${tc.name.slice(0, 20)}`,
          category: "dist",
          preset_json: tc.preset,
          tone3000_refs: [],
        }),
      });
      expect(res.status, tc.name).toBe(400);
      const data = (await res.json()) as { error: string; message: string };
      expect(data.error, tc.name).toBe(tc.expectedCode);
      if (tc.expectedFile) {
        expect(data.message, tc.name).toContain(tc.expectedFile);
      }
    }
  });

  it("rejects non-PNG magic bytes, wrong dimensions, truncated PNG, and >512 KB PNG", async () => {
    const user = await authUserViaEmail("png@example.com", "pngtester");

    const fakeWav = new Uint8Array([0x52, 0x49, 0x46, 0x46, ...new Uint8Array(64)]);
    const wrongSizePng = makeValidPng(320, 180);
    const truncatedPng = makeValidPng(640, 360).slice(0, 40);
    const hugePng = makeValidPng(640, 360, 525 * 1024);

    for (const [label, bytes, expectedErr] of [
      ["fake wav", fakeWav, "invalid_image"],
      ["wrong dims", wrongSizePng, "invalid_image_dimensions"],
      ["truncated", truncatedPng, "invalid_image"],
      ["oversized", hugePng, "image_too_large"],
    ] as const) {
      const fd = new FormData();
      fd.set("title", `Image Test ${label}`);
      fd.set("category", "clean");
      fd.set("preset_json", JSON.stringify(makeFactoryPreset()));
      fd.set("board_image", new File([bytes], "board.png", { type: "image/png" }));

      const res = await SELF.fetch("https://api.namstage.com/v1/rigs", {
        method: "POST",
        headers: { Authorization: `Bearer ${user.accessToken}` },
        body: fd,
      });
      expect(res.status, label).toBe(400);
      const data = (await res.json()) as { error: string };
      expect(data.error, label).toBe(expectedErr);
    }
  });

  it("accepts factory, TONE3000-linked, and optional VST3 rigs (JSON + multipart) and serves PNG from R2", async () => {
    const user = await authUserViaEmail("creator@example.com", "creator");

    // 1. Factory + JSON base64 PNG
    const r1 = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${user.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Tight 5150 Rhythm",
        category: "dist",
        note: "Classic boosted high gain tone.",
        gear_meta: "Drop C, Humbucker",
        preset_json: makeFactoryPreset(),
        board_image_png_b64: validPngB64,
      }),
    });
    expect(r1.status).toBe(201);
    const d1 = (await r1.json()) as {
      rig: { id: string; slug: string; board_image_url: string; has_external_plugins: boolean };
    };
    expect(d1.rig.slug).toBe("tight-5150-rhythm");
    expect(d1.rig.has_external_plugins).toBe(false);
    expect(d1.rig.board_image_url).toContain(`/media/boards/${d1.rig.id}.png`);

    const imgRes = await SELF.fetch(d1.rig.board_image_url);
    expect(imgRes.status).toBe(200);
    expect(imgRes.headers.get("Content-Type")).toBe("image/png");
    expect(imgRes.headers.get("X-Content-Type-Options")).toBe("nosniff");

    // 2. TONE3000-linked rig
    const r2 = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${user.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Warm Plexi Crunch",
        category: "crunch",
        preset_json: makeFactoryPreset({ nam_model_path: "t3k://42069/v2" }),
        tone3000_refs: [
          {
            tone_id: "42069",
            variant_id: "v2",
            title: "1968 Plexi Lead",
            creator: "toneguy",
            gear: "Marshall 1959SLP",
            format: "nam",
          },
        ],
      }),
    });
    expect(r2.status).toBe(201);

    // 3. Optional External VST3 rig via multipart/form-data
    const fd = new FormData();
    fd.set("title", "Ambient Shimmer Verb");
    fd.set("category", "special");
    fd.set("note", "Uses optional <script>alert(1)</script> reverb.");
    fd.set(
      "preset_json",
      JSON.stringify(
        makeFactoryPreset({
          chain: [
            { type: "core", amp: { type: "amp", enabled: true }, cab: { type: "cab", enabled: true } },
            {
              type: "ext_fx",
              enabled: true,
              ext_fx: {
                format: "vst3",
                name: "Valhalla VintageVerb",
                vendor: "Valhalla DSP",
                uid: "VVV-001",
                path: "",
                state_b64: bytesToBase64(new Uint8Array([1, 2, 3, 4])),
              },
            },
          ],
        }),
      ),
    );
    fd.set("board_image", new File([makeValidPng(640, 360)], "board.png", { type: "image/png" }));

    const r3 = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}` },
      body: fd,
    });
    expect(r3.status).toBe(201);
    const d3 = (await r3.json()) as {
      rig: { slug: string; has_external_plugins: boolean; external_plugins: Array<{ name: string }> };
    };
    expect(d3.rig.has_external_plugins).toBe(true);
    expect(d3.rig.external_plugins[0]?.name).toBe("Valhalla VintageVerb");

    // Verify daily rate limit (5 rigs/day for <7 day old account)
    for (let i = 0; i < 2; i++) {
      const ok = await SELF.fetch("https://api.namstage.com/v1/rigs", {
        method: "POST",
        headers: {
          Authorization: `Bearer ${user.accessToken}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          title: `Clean Rig ${i + 1}`,
          category: "clean",
          preset_json: makeFactoryPreset(),
        }),
      });
      expect(ok.status).toBe(201);
    }
    const sixth = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${user.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Over Limit Rig",
        category: "lead",
        preset_json: makeFactoryPreset(),
      }),
    });
    expect(sixth.status).toBe(429);
  });
});

describe("feed, filters, pagination, actions, moderation & public web pages", () => {
  it("supports cat, native_only, q, sort, pagination, downloads debounce, favorites, admin feature, auto-hide, and SSR pages", async () => {
    const admin = await authUserViaEmail("admin@example.com", "alejandro", "198.51.100.11");
    const u1 = await authUserViaEmail("u1@example.com", "shredone", "198.51.100.12");
    const u2 = await authUserViaEmail("u2@example.com", "bluesman", "198.51.100.13");
    const u3 = await authUserViaEmail("u3@example.com", "shoegazer", "198.51.100.14");

    await env.DB.prepare("UPDATE users SET is_admin = 1, is_verified = 1 WHERE id = ?")
      .bind(admin.userId)
      .run();

    // Seed 3 rigs
    const createRig = async (
      token: string,
      title: string,
      category: string,
      preset: Record<string, unknown>,
      note = "",
      t3k: Array<Record<string, string>> = [],
    ) => {
      const res = await SELF.fetch("https://api.namstage.com/v1/rigs", {
        method: "POST",
        headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json" },
        body: JSON.stringify({
          title,
          category,
          note,
          preset_json: preset,
          tone3000_refs: t3k,
          board_image_png_b64: validPngB64,
        }),
      });
      expect(res.status).toBe(201);
      return ((await res.json()) as { rig: { id: string; slug: string } }).rig;
    };

    const rigA = await createRig(
      admin.accessToken,
      "Mesa Recto Crunch",
      "dist",
      makeFactoryPreset({ nam_model_path: "t3k://101/main" }),
      "Tight rhythm tone <script>xss()</script>",
      [{ tone_id: "101", variant_id: "main", title: "Dual Rec Orange", creator: "alex", gear: "Mesa", format: "nam" }],
    );
    const rigB = await createRig(
      u1.accessToken,
      "Twin Sparkle Clean",
      "clean",
      makeFactoryPreset(),
      "Spring studio clean",
    );
    const rigC = await createRig(
      u2.accessToken,
      "Ambient Cloud Lead",
      "lead",
      makeFactoryPreset({
        chain: [
          { type: "core", amp: { type: "amp", enabled: true }, cab: { type: "cab", enabled: true } },
          {
            type: "ext_fx",
            enabled: true,
            ext_fx: { format: "vst3", name: "SuperDelay", vendor: "Acme", uid: "SD1", path: "", state_b64: "" },
          },
        ],
      }),
      "Wide stereo lead",
    );

    // Non-admin feature rejected, admin feature succeeds
    const nonAdminFeat = await SELF.fetch(`https://api.namstage.com/v1/admin/rigs/${rigB.id}/feature`, {
      method: "POST",
      headers: { Authorization: `Bearer ${u1.accessToken}` },
    });
    expect(nonAdminFeat.status).toBe(403);

    const adminFeat = await SELF.fetch(`https://api.namstage.com/v1/admin/rigs/${rigB.id}/feature`, {
      method: "POST",
      headers: { Authorization: `Bearer ${admin.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ featured: true }),
    });
    expect(adminFeat.status).toBe(200);
    expect(((await adminFeat.json()) as { is_featured: boolean }).is_featured).toBe(true);

    // Download debounce (same IP twice counts once; different user counts again)
    const dl1 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/download`, {
      method: "POST",
      headers: { "CF-Connecting-IP": "203.0.113.5" },
    });
    expect(((await dl1.json()) as { downloads_count: number; counted: boolean }).counted).toBe(true);
    const dl2 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/download`, {
      method: "POST",
      headers: { "CF-Connecting-IP": "203.0.113.5" },
    });
    const dl2Json = (await dl2.json()) as { downloads_count: number; counted: boolean };
    expect(dl2Json.counted).toBe(false);
    expect(dl2Json.downloads_count).toBe(1);

    const dl3 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/download`, {
      method: "POST",
      headers: { Authorization: `Bearer ${u2.accessToken}` },
    });
    expect(((await dl3.json()) as { downloads_count: number }).downloads_count).toBe(2);

    // Favorites add/idempotent/remove
    const fav1 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/favorite`, {
      method: "PUT",
      headers: { Authorization: `Bearer ${u1.accessToken}` },
    });
    expect(((await fav1.json()) as { favorites_count: number }).favorites_count).toBe(1);
    const favDup = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/favorite`, {
      method: "PUT",
      headers: { Authorization: `Bearer ${u1.accessToken}` },
    });
    expect(((await favDup.json()) as { favorites_count: number }).favorites_count).toBe(1);

    // Feed filtering: native_only, cat, q, sort, pagination
    const nativeRes = await SELF.fetch("https://api.namstage.com/v1/rigs?native_only=1");
    const nativeData = (await nativeRes.json()) as { items: Array<{ id: string }>; total: number };
    expect(nativeData.total).toBe(2);
    expect(nativeData.items.some((i) => i.id === rigC.id)).toBe(false);

    const catRes = await SELF.fetch("https://api.namstage.com/v1/rigs?cat=clean");
    const catData = (await catRes.json()) as { items: Array<{ id: string }> };
    expect(catData.items.map((i) => i.id)).toEqual([rigB.id]);

    const qRes = await SELF.fetch("https://api.namstage.com/v1/rigs?q=recto");
    const qData = (await qRes.json()) as { items: Array<{ id: string }> };
    expect(qData.items.map((i) => i.id)).toEqual([rigA.id]);

    const featRes = await SELF.fetch("https://api.namstage.com/v1/rigs?sort=featured&page=1&page_size=2");
    const featData = (await featRes.json()) as { items: Array<{ id: string }>; has_more: boolean; total: number };
    expect(featData.items[0]?.id).toBe(rigB.id);
    expect(featData.has_more).toBe(true);
    expect(featData.total).toBe(3);

    const popRes = await SELF.fetch("https://api.namstage.com/v1/rigs?sort=popular");
    const popData = (await popRes.json()) as { items: Array<{ id: string }> };
    expect(popData.items[0]?.id).toBe(rigA.id);

    const savedRes = await SELF.fetch("https://api.namstage.com/v1/rigs?sort=saved", {
      headers: { Authorization: `Bearer ${u1.accessToken}` },
    });
    const savedData = (await savedRes.json()) as { items: Array<{ id: string; favorited_by_me: boolean }> };
    expect(savedData.items[0]?.id).toBe(rigA.id);
    expect(savedData.items[0]?.favorited_by_me).toBe(true);

    // Public web pages
    const rigHtmlRes = await SELF.fetch(`https://namstage.com/rigs/${rigA.slug}`);
    expect(rigHtmlRes.status).toBe(200);
    const rigHtml = await rigHtmlRes.text();
    expect(rigHtml).toContain("namstage://rig/" + rigA.slug);
    expect(rigHtml).toContain("og:image");
    expect(rigHtml).toContain("Dual Rec Orange");
    expect(rigHtml).not.toContain("<script>xss()</script>");
    expect(rigHtml).toContain("&lt;script&gt;xss()&lt;/script&gt;");
    expect(rigHtml).not.toContain("\u2014");

    const profHtmlRes = await SELF.fetch("https://namstage.com/@alejandro");
    expect(profHtmlRes.status).toBe(200);
    const profHtml = await profHtmlRes.text();
    expect(profHtml).toContain("Reapertips");
    expect(profHtml).toContain("Mesa Recto Crunch");
    expect(profHtml).not.toContain("\u2014");

    const termsHtmlRes = await SELF.fetch("https://namstage.com/terms");
    expect(termsHtmlRes.status).toBe(200);
    const termsHtml = await termsHtmlRes.text();
    expect(termsHtml).toContain("dmca@namstage.com");
    expect(termsHtml).not.toContain("\u2014");

    // 3 unique reports auto-hide rig + fire webhook; duplicate report rejected with 409
    const rep1 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/report`, {
      method: "POST",
      headers: { Authorization: `Bearer ${u1.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ reason: "Copyright check 1" }),
    });
    expect(rep1.status).toBe(200);
    const repDup = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/report`, {
      method: "POST",
      headers: { Authorization: `Bearer ${u1.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ reason: "Duplicate report" }),
    });
    expect(repDup.status).toBe(409);

    const rep2 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/report`, {
      method: "POST",
      headers: { Authorization: `Bearer ${u2.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ reason: "Copyright check 2" }),
    });
    expect(((await rep2.json()) as { status: string }).status).toBe("active");

    const rep3 = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/report`, {
      method: "POST",
      headers: { Authorization: `Bearer ${u3.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ reason: "Copyright check 3" }),
    });
    const rep3Data = (await rep3.json()) as { status: string; reports_count: number };
    expect(rep3Data.reports_count).toBe(3);
    expect(rep3Data.status).toBe("hidden");
    expect(webhookCalls.length).toBe(1);
    expect(webhookCalls[0]?.body).toContain("rig_auto_hidden");

    // Hidden rig disappears from public API and web page
    const hiddenGet = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}`);
    expect(hiddenGet.status).toBe(404);
    const hiddenWeb = await SELF.fetch(`https://namstage.com/rigs/${rigA.slug}`);
    expect(hiddenWeb.status).toBe(404);

    // Non-owner DELETE rejected; owner DELETE succeeds and removes rig
    const badDel = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigB.id}`, {
      method: "DELETE",
      headers: { Authorization: `Bearer ${u2.accessToken}` },
    });
    expect(badDel.status).toBe(403);

    const okDel = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigB.id}`, {
      method: "DELETE",
      headers: { Authorization: `Bearer ${u1.accessToken}` },
    });
    expect(okDel.status).toBe(200);
    expect((await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigB.id}`)).status).toBe(404);
    expect(await env.MEDIA_BUCKET.get(`boards/${rigB.id}.png`)).toBeNull();

    // DELETE /favorite decrements favorites_count cleanly
    const favDel = await SELF.fetch(`https://api.namstage.com/v1/rigs/${rigA.id}/favorite`, {
      method: "DELETE",
      headers: { Authorization: `Bearer ${u1.accessToken}` },
    });
    expect(favDel.status).toBe(200);
    expect(((await favDel.json()) as { favorites_count: number }).favorites_count).toBe(0);

    // GET /v1/users/:handle returns public profile + stats + pagination
    const profApi = await SELF.fetch("https://api.namstage.com/v1/users/bluesman");
    expect(profApi.status).toBe(200);
    const profJson = (await profApi.json()) as {
      user: { handle: string; email?: string };
      stats: { rigs_count: number };
      rigs: { items: Array<{ id: string }> };
    };
    expect(profJson.user.handle).toBe("bluesman");
    expect(profJson.user.email).toBeUndefined(); // never leak private email on public profile
    expect(profJson.stats.rigs_count).toBe(1);
    expect(profJson.rigs.items[0]?.id).toBe(rigC.id);

    // 404 HTML for unknown rig and profile
    expect((await SELF.fetch("https://namstage.com/rigs/does-not-exist")).status).toBe(404);
    expect((await SELF.fetch("https://namstage.com/@nobodyhere")).status).toBe(404);
  });

  it("rejects preset_json > 128 KB and allows established accounts (>7 days) past 5 rigs/day", async () => {
    const user = await authUserViaEmail("veteran@example.com", "veteran", "198.51.100.55");
    await env.DB.prepare("UPDATE users SET created_at = ? WHERE id = ?")
      .bind(Math.floor(Date.now() / 1000) - 14 * 86400, user.userId)
      .run();

    const oversized = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({
        title: "Too Big Rig",
        category: "dist",
        preset_json: makeFactoryPreset({ active_preset_name: "X".repeat(130 * 1024) }),
      }),
    });
    expect(oversized.status).toBe(400);
    expect(((await oversized.json()) as { error: string }).error).toBe("preset_too_large");

    for (let i = 0; i < 6; i++) {
      const r = await SELF.fetch("https://api.namstage.com/v1/rigs", {
        method: "POST",
        headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
        body: JSON.stringify({
          title: `Vet Rig ${i + 1}`,
          category: "crunch",
          preset_json: makeFactoryPreset(),
        }),
      });
      expect(r.status, `rig ${i + 1}`).toBe(201);
    }
  });
});

describe("security hardening & profile social links", () => {
  it("enforces avatar PNG CRC, streaming size limit, cooldown, and sandbox CSP", async () => {
    const user = await authUserViaEmail("sec@example.com", "secuser", "198.51.100.77");

    // Raw binary body > 256 KB rejected with 413
    const tooBig = new Uint8Array(256 * 1024 + 32);
    const bigRes = await SELF.fetch("https://api.namstage.com/v1/me/avatar", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "image/png" },
      body: tooBig,
    });
    expect(bigRes.status).toBe(413);

    // Corrupt CRC-32 inside valid-dimension PNG rejected with 400
    const badCrc = makeValidPng(128, 128, 24);
    badCrc[badCrc.length - 15] = (badCrc[badCrc.length - 15] ?? 0) ^ 0xff;
    const badRes = await SELF.fetch("https://api.namstage.com/v1/me/avatar", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "image/png" },
      body: badCrc,
    });
    expect(badRes.status).toBe(400);

    // Valid avatar upload succeeds and serves with sandbox CSP + nosniff
    const goodPng = makeValidPng(128, 128, 24);
    const okRes = await SELF.fetch("https://api.namstage.com/v1/me/avatar", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "image/png" },
      body: goodPng,
    });
    expect(okRes.status).toBe(200);
    const okJson = (await okRes.json()) as { avatar_url: string };
    const mediaRes = await SELF.fetch(okJson.avatar_url);
    expect(mediaRes.status).toBe(200);
    expect(mediaRes.headers.get("X-Content-Type-Options")).toBe("nosniff");
    expect(mediaRes.headers.get("Content-Security-Policy")).toBe("sandbox");

    // Immediate second upload blocked by 10s cooldown
    const rapidRes = await SELF.fetch("https://api.namstage.com/v1/me/avatar", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "image/png" },
      body: goodPng,
    });
    expect(rapidRes.status).toBe(429);
  });

  it("rejects nested __proto__ keys inside preset_json", async () => {
    const user = await authUserViaEmail("proto@example.com", "protouser", "198.51.100.78");
    const rawBody = `{"title":"Proto Test","category":"dist","preset_json":{"version":4,"params":{"__proto__":{"polluted":true}}}}`;
    const res = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
      body: rawBody,
    });
    expect(res.status).toBe(400);
  });

  it("validates YouTube, Instagram, and Website links strictly and renders SSR icons", async () => {
    const user = await authUserViaEmail("creator@example.com", "creator99", "198.51.100.79");

    // Reject spoofed YouTube host
    const badYt = await SELF.fetch("https://api.namstage.com/v1/me", {
      method: "PATCH",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ youtube_url: "https://evil.example/@me" }),
    });
    expect(badYt.status).toBe(400);

    // Reject javascript: website URL
    const badWeb = await SELF.fetch("https://api.namstage.com/v1/me", {
      method: "PATCH",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ website_url: "javascript:alert(1)" }),
    });
    expect(badWeb.status).toBe(400);

    // Reject spoofed Instagram host
    const badIg = await SELF.fetch("https://api.namstage.com/v1/me", {
      method: "PATCH",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({ instagram_url: "http://instagram.com/reapertips" }),
    });
    expect(badIg.status).toBe(400);

    // Valid links save and render on /@creator99
    const okPatch = await SELF.fetch("https://api.namstage.com/v1/me", {
      method: "PATCH",
      headers: { Authorization: `Bearer ${user.accessToken}`, "Content-Type": "application/json" },
      body: JSON.stringify({
        display_name: "Creator Nine",
        bio: "Guitar tones & rigs.",
        website_url: "https://reapertips.com",
        youtube_url: "https://www.youtube.com/@reapertips",
        instagram_url: "https://www.instagram.com/reapertips",
      }),
    });
    expect(okPatch.status).toBe(200);

    const htmlRes = await SELF.fetch("https://namstage.com/@creator99");
    expect(htmlRes.status).toBe(200);
    const html = await htmlRes.text();
    expect(html).toContain("https://reapertips.com");
    expect(html).toContain("https://www.youtube.com/@reapertips");
    expect(html).toContain("https://www.instagram.com/reapertips");
    expect(html).toContain('rel="noopener noreferrer"');
  });

  it("accepts R3/R4 preset keys (master_bpm, time_sig, metronome, output monitor) and display labels ending in .nam", async () => {
    const user = await authUserViaEmail("r4keys@example.com", "r4keysuser", "198.51.100.80");
    const preset = makeFactoryPreset({
      active_preset_name: "5150.nam",
      master_bpm: 128,
      tempo_follow_host: false,
      time_sig_num: 4,
      time_sig_den: 4,
      metronome_rhythm: 1,
      metronome_beat_states: [2, 1, 1, 1],
      output_mono_check: false,
      output_dim_12db: false,
      dual_enabled: false,
      scenes: [{ populated: true, name: "Lead", dual_enabled: true }],
    });
    const res = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${user.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "R4 Full Schema Rig",
        category: "dist",
        tags: ["metal", "high gain"],
        preset_json: preset,
      }),
    });
    expect(res.status).toBe(201);
    const created = (await res.json()) as { rig: { id: string; slug: string } };

    // HEAD requests on public pages return 200 with empty body
    const headTerms = await SELF.fetch("https://namstage.com/terms", { method: "HEAD" });
    expect(headTerms.status).toBe(200);
    expect(await headTerms.text()).toBe("");
    const headRig = await SELF.fetch(`https://namstage.com/rigs/${created.rig.slug}`, { method: "HEAD" });
    expect(headRig.status).toBe(200);

    // type=dual uses top-level json_extract, not LIKE over scenes[]
    const dualFeed = await SELF.fetch("https://api.namstage.com/v1/rigs?type=dual");
    const dualData = (await dualFeed.json()) as { items: Array<{ id: string }> };
    expect(dualData.items.some((i) => i.id === created.rig.id)).toBe(false);

    const singleFeed = await SELF.fetch("https://api.namstage.com/v1/rigs?type=single");
    const singleData = (await singleFeed.json()) as { items: Array<{ id: string }> };
    expect(singleData.items.some((i) => i.id === created.rig.id)).toBe(true);

    // Invalid tag characters rejected
    const badTag = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${user.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Bad Tag Rig",
        category: "clean",
        tags: ['bad"tag'],
        preset_json: makeFactoryPreset(),
      }),
    });
    expect(badTag.status).toBe(400);

    // Invalid Bearer on ?fav=1 returns 401 so clients refresh instead of silently seeing empty
    const favExpired = await SELF.fetch("https://api.namstage.com/v1/rigs?fav=1", {
      headers: { Authorization: "Bearer invalid.jwt.token" },
    });
    expect(favExpired.status).toBe(401);

    // Banning author hides their rigs from feed and detail
    await env.DB.prepare("UPDATE users SET is_banned = 1 WHERE handle = ?").bind("r4keysuser").run();
    const afterBanDetail = await SELF.fetch(`https://api.namstage.com/v1/rigs/${created.rig.id}`);
    expect(afterBanDetail.status).toBe(404);
    const afterBanFeed = await SELF.fetch("https://api.namstage.com/v1/rigs");
    const afterBanJson = (await afterBanFeed.json()) as { items: Array<{ id: string }> };
    expect(afterBanJson.items.some((i) => i.id === created.rig.id)).toBe(false);
  });

  it("exempts featured rigs from auto-hide on 3 reports and counts soft-deleted rigs toward daily publish limit", async () => {
    const user = await authUserViaEmail("featured@example.com", "featcreator", "198.51.100.81");
    const pub = async (n: number) =>
      SELF.fetch("https://api.namstage.com/v1/rigs", {
        method: "POST",
        headers: {
          Authorization: `Bearer ${user.accessToken}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          title: `Daily Rig Number ${n}`,
          category: "crunch",
          preset_json: makeFactoryPreset(),
        }),
      });

    // Publish 5 (new account limit), delete #1, try #6 -> still 429
    let firstId = "";
    for (let i = 1; i <= 5; i++) {
      const r = await pub(i);
      expect(r.status).toBe(201);
      if (i === 1) {
        const j = (await r.json()) as { rig: { id: string } };
        firstId = j.rig.id;
      }
    }
    const delRes = await SELF.fetch(`https://api.namstage.com/v1/rigs/${firstId}`, {
      method: "DELETE",
      headers: { Authorization: `Bearer ${user.accessToken}` },
    });
    expect(delRes.status).toBe(200);
    const sixth = await pub(6);
    expect(sixth.status).toBe(429);

    // Mark remaining rig featured and report 3 times -> should stay active
    const listRes = await SELF.fetch("https://api.namstage.com/v1/rigs?author=featcreator");
    const listJson = (await listRes.json()) as { items: Array<{ id: string }> };
    const featId = listJson.items[0]!.id;
    await env.DB.prepare("UPDATE rigs SET is_featured = 1 WHERE id = ?").bind(featId).run();

    // Unauthenticated report must be rejected with 401
    const anonRep = await SELF.fetch(`https://api.namstage.com/v1/rigs/${featId}/report`, {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        "CF-Connecting-IP": "198.51.100.89",
      },
      body: JSON.stringify({ reason: "Anonymous report attempt" }),
    });
    expect(anonRep.status).toBe(401);

    // 3 signed-in reports on a featured rig still keep it active
    for (let i = 0; i < 3; i++) {
      const reporter = await authUserViaEmail(
        `featrep${i + 1}@example.com`,
        `featrep${i + 1}`,
        `198.51.100.${90 + i}`,
      );
      const rep = await SELF.fetch(`https://api.namstage.com/v1/rigs/${featId}/report`, {
        method: "POST",
        headers: {
          Authorization: `Bearer ${reporter.accessToken}`,
          "Content-Type": "application/json",
          "CF-Connecting-IP": `198.51.100.${90 + i}`,
        },
        body: JSON.stringify({ reason: `Report attempt ${i + 1}` }),
      });
      expect(rep.status).toBe(200);
      const repJson = (await rep.json()) as { status: string };
      expect(repJson.status).toBe("active");
    }
  });

  it("private circle invites, private rig bundles, and strict zero-leak isolation", async () => {
    const admin = await authUserViaEmail("circleadmin@example.com", "circleadmin", "198.51.100.120");
    const friend = await authUserViaEmail("circlefriend@example.com", "circlefriend", "198.51.100.121");
    const outsider = await authUserViaEmail("outsider@example.com", "outsider", "198.51.100.122");

    await env.DB.prepare("UPDATE users SET is_admin = 1 WHERE id = ?").bind(admin.userId).run();

    // Outsider cannot list private scope or create invites (404 to hide existence)
    const outsiderPrivList = await SELF.fetch("https://api.namstage.com/v1/rigs?scope=private", {
      headers: { Authorization: `Bearer ${outsider.accessToken}` },
    });
    expect(outsiderPrivList.status).toBe(404);

    const outsiderInviteAttempt = await SELF.fetch("https://api.namstage.com/v1/admin/circle/invites", {
      method: "POST",
      headers: { Authorization: `Bearer ${outsider.accessToken}` },
    });
    expect(outsiderInviteAttempt.status).toBe(404);

    // Admin creates a single-use invite
    const createInvRes = await SELF.fetch("https://api.namstage.com/v1/admin/circle/invites", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${admin.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ note: "For friend", max_uses: 1, expires_days: 7 }),
    });
    expect(createInvRes.status).toBe(201);
    const invData = (await createInvRes.json()) as { id: string; code: string; invite_url: string };
    expect(invData.code.length).toBeGreaterThanOrEqual(24);
    expect(invData.invite_url).toContain(`/invite/${invData.code}`);

    // Invite web page loads for valid code and 404s for invalid code
    const badPage = await SELF.fetch("https://namstage.com/invite/invalidcode1234567890");
    expect(badPage.status).toBe(404);
    const goodPage = await SELF.fetch(`https://namstage.com/invite/${invData.code}`);
    expect(goodPage.status).toBe(200);
    expect(goodPage.headers.get("X-Robots-Tag")).toContain("noindex");

    // Friend accepts invite via authenticated endpoint
    const acceptRes = await SELF.fetch("https://api.namstage.com/v1/circle/invites/accept", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${friend.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ code: invData.invite_url }),
    });
    expect(acceptRes.status).toBe(200);
    const acceptJson = (await acceptRes.json()) as { user: { in_private_circle: boolean } };
    expect(acceptJson.user.in_private_circle).toBe(true);

    // Single-use invite is now burned: outsider cannot reuse it
    const reuseRes = await SELF.fetch("https://api.namstage.com/v1/circle/invites/accept", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${outsider.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ code: invData.code }),
    });
    expect(reuseRes.status).toBe(404);

    // Public profile never exposes in_private_circle
    const pubProfile = await SELF.fetch("https://api.namstage.com/v1/users/circlefriend");
    expect(pubProfile.status).toBe(200);
    const pubProfileJson = (await pubProfile.json()) as { user: Record<string, unknown> };
    expect(pubProfileJson.user.in_private_circle).toBeUndefined();

    // Friend publishes a private rig with a custom local .nam path and a .namrig ZIP bundle + PNG
    const fakeZip = new Uint8Array([
      0x50, 0x4b, 0x03, 0x04, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xde, 0xad,
    ]);
    const form = new FormData();
    form.set("title", "Secret Friend Custom Amp");
    form.set("category", "dist");
    form.set("visibility", "private");
    form.set("note", "Our custom capture");
    form.set(
      "preset_json",
      JSON.stringify({
        version: 2,
        nam_model_path: "/Users/friend/MyCaptures/Custom5150.nam",
        cab_a_ir_path: "/Users/friend/MyIRs/CustomV30.wav",
        chain: [{ type: "amp", enabled: true }],
      }),
    );
    form.set("board_image", new Blob([makeValidPng(640, 360)], { type: "image/png" }), "board.png");
    form.set("rig_bundle", new Blob([fakeZip], { type: "application/zip" }), "rig.namrig");

    const pubPrivRes = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: { Authorization: `Bearer ${friend.accessToken}` },
      body: form,
    });
    expect(pubPrivRes.status).toBe(201);
    const privCreated = (await pubPrivRes.json()) as {
      rig: { id: string; slug: string; visibility: string; has_bundle: boolean; board_image_url: string };
    };
    expect(privCreated.rig.visibility).toBe("private");
    expect(privCreated.rig.has_bundle).toBe(true);
    expect(privCreated.rig.board_image_url).toContain(`/v1/rigs/${privCreated.rig.id}/board`);

    // Zero-leak checks: public feed, public profile, public web page, outsider detail/bundle/board ALL hide it
    const pubFeed = await SELF.fetch("https://api.namstage.com/v1/rigs?q=Secret");
    const pubFeedJson = (await pubFeed.json()) as { items: unknown[] };
    expect(pubFeedJson.items.length).toBe(0);

    const pubUserRigs = await SELF.fetch("https://api.namstage.com/v1/users/circlefriend");
    const pubUserRigsJson = (await pubUserRigs.json()) as { stats: { rigs_count: number }; rigs: { items: unknown[] } };
    expect(pubUserRigsJson.stats.rigs_count).toBe(0);
    expect(pubUserRigsJson.rigs.items.length).toBe(0);

    const webRigPage = await SELF.fetch(`https://namstage.com/rigs/${privCreated.rig.slug}`);
    expect(webRigPage.status).toBe(404);

    const outsiderDetail = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}`, {
      headers: { Authorization: `Bearer ${outsider.accessToken}` },
    });
    expect(outsiderDetail.status).toBe(404);

    const outsiderBundle = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}/bundle`, {
      headers: { Authorization: `Bearer ${outsider.accessToken}` },
    });
    expect(outsiderBundle.status).toBe(404);

    const outsiderBoard = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}/board`, {
      headers: { Authorization: `Bearer ${outsider.accessToken}` },
    });
    expect(outsiderBoard.status).toBe(404);

    // Admin (in circle) can list private scope, fetch board PNG, and download exact .namrig bundle bytes
    const privFeed = await SELF.fetch("https://api.namstage.com/v1/rigs?scope=private", {
      headers: { Authorization: `Bearer ${admin.accessToken}` },
    });
    expect(privFeed.status).toBe(200);
    const privFeedJson = (await privFeed.json()) as { items: { id: string; has_bundle: boolean }[] };
    expect(privFeedJson.items.some((r) => r.id === privCreated.rig.id && r.has_bundle)).toBe(true);

    const boardRes = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}/board`, {
      headers: { Authorization: `Bearer ${admin.accessToken}` },
    });
    expect(boardRes.status).toBe(200);

    const bundleRes = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}/bundle`, {
      headers: { Authorization: `Bearer ${admin.accessToken}` },
    });
    expect(bundleRes.status).toBe(200);
    const dlBytes = new Uint8Array(await bundleRes.arrayBuffer());
    expect(Array.from(dlBytes)).toEqual(Array.from(fakeZip));

    // Author can PATCH private rig metadata (title, 500-char note, gear_meta, tags, custom cover PNG)
    const longNote = "Updated description with guitar, pickups, tuning, and playing tips. ".repeat(5).trim();
    const patchRes = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}`, {
      method: "PATCH",
      headers: {
        Authorization: `Bearer ${friend.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Secret Friend Amp v2",
        category: "lead",
        note: longNote,
        gear_meta: "Suhr Modern · Drop D · Bridge",
        tags: ["Metal", "Lead"],
        board_image_png_b64: validPngB64,
      }),
    });
    expect(patchRes.status).toBe(200);
    const patchedJson = (await patchRes.json()) as {
      rig: { title: string; category: string; note: string; gear_meta: string; tags: string[]; board_image_url: string };
    };
    expect(patchedJson.rig.title).toBe("Secret Friend Amp v2");
    expect(patchedJson.rig.category).toBe("lead");
    expect(patchedJson.rig.note).toBe(longNote);
    expect(patchedJson.rig.gear_meta).toBe("Suhr Modern · Drop D · Bridge");
    expect(patchedJson.rig.tags).toEqual(["Metal", "Lead"]);
    expect(patchedJson.rig.board_image_url).toContain("?v=");

    // Outsider cannot PATCH friend's private rig (404 so existence is not leaked)
    const outsiderPatch = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}`, {
      method: "PATCH",
      headers: {
        Authorization: `Bearer ${outsider.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ title: "Hijacked Title" }),
    });
    expect(outsiderPatch.status).toBe(404);

    // Delete cleans up private rig
    const delRes = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}`, {
      method: "DELETE",
      headers: { Authorization: `Bearer ${friend.accessToken}` },
    });
    expect(delRes.status).toBe(200);

    const afterDelBundle = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privCreated.rig.id}/bundle`, {
      headers: { Authorization: `Bearer ${admin.accessToken}` },
    });
    expect(afterDelBundle.status).toBe(404);
  });

  it("supports threaded comments and unread notifications on public and private rigs with privacy isolation", async () => {
    const owner = await authUserViaEmail("comm-owner@namstage.test", "commowner");
    const friend = await authUserViaEmail("comm-friend@namstage.test", "commfriend");
    const outsider = await authUserViaEmail("comm-outsider@namstage.test", "commoutsider");

    // Promote owner and friend into Private Circle
    await env.DB.prepare("UPDATE users SET is_admin = 1, in_private_circle = 1 WHERE id = ?")
      .bind(owner.userId)
      .run();
    await env.DB.prepare("UPDATE users SET in_private_circle = 1 WHERE id = ?")
      .bind(friend.userId)
      .run();

    // Publish 1 public rig (owner) and 1 private rig (owner)
    const pubRes = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${owner.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Public Comment Rig",
        category: "dist",
        note: "Public tone for testing comments",
        preset_json: makeFactoryPreset(),
        board_png_base64: validPngB64,
      }),
    });
    expect(pubRes.status).toBe(201);
    const pubRig = (await pubRes.json<{ rig: { id: string; comments_count: number } }>()).rig;
    expect(pubRig.comments_count).toBe(0);

    const privRes = await SELF.fetch("https://api.namstage.com/v1/rigs", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${owner.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title: "Private Vault Rig",
        category: "lead",
        note: "Private tone for testing comments",
        visibility: "private",
        preset_json: makeFactoryPreset(),
        board_png_base64: validPngB64,
      }),
    });
    expect(privRes.status).toBe(201);
    const privRig = (await privRes.json<{ rig: { id: string } }>()).rig;

    // 1. Friend comments on owner's public rig -> owner gets unread notification
    const c1Res = await SELF.fetch(`https://api.namstage.com/v1/rigs/${pubRig.id}/comments`, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${friend.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ body: "Super tight low end!" }),
    });
    expect(c1Res.status).toBe(201);
    const c1Json = await c1Res.json<{ comment: { id: string; body: string }; comments_count: number }>();
    expect(c1Json.comments_count).toBe(1);

    // 2. Owner replies to friend's comment -> friend gets 'reply' notification, owner gets NO self-notification
    const r1Res = await SELF.fetch(`https://api.namstage.com/v1/rigs/${pubRig.id}/comments`, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${owner.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ body: "Thanks! Try the Delay on leads.", parent_id: c1Json.comment.id }),
    });
    expect(r1Res.status).toBe(201);
    const r1Json = await r1Res.json<{ comment: { id: string; parent_id: string }; comments_count: number }>();
    expect(r1Json.comment.parent_id).toBe(c1Json.comment.id);
    expect(r1Json.comments_count).toBe(2);

    // Check threaded listing
    const listPub = await SELF.fetch(`https://api.namstage.com/v1/rigs/${pubRig.id}/comments`);
    expect(listPub.status).toBe(200);
    const listPubJson = await listPub.json<{ total: number; items: Array<{ id: string; replies: Array<{ id: string }> }> }>();
    expect(listPubJson.total).toBe(2);
    expect(listPubJson.items.length).toBe(1);
    expect(listPubJson.items[0]?.replies.length).toBe(1);

    // Check notifications for owner (1 unread: friend's comment) and friend (1 unread: owner's reply)
    const ownerNotifs1 = await SELF.fetch("https://api.namstage.com/v1/notifications", {
      headers: { Authorization: `Bearer ${owner.accessToken}` },
    });
    expect(ownerNotifs1.status).toBe(200);
    const ownerNotifs1Json = await ownerNotifs1.json<{
      unread_count: number;
      items: Array<{ id: string; type: string; rig_id: string; is_read: boolean }>;
    }>();
    expect(ownerNotifs1Json.unread_count).toBe(1);
    expect(ownerNotifs1Json.items[0]?.type).toBe("comment");
    expect(ownerNotifs1Json.items[0]?.is_read).toBe(false);

    const friendNotifs = await SELF.fetch("https://api.namstage.com/v1/notifications", {
      headers: { Authorization: `Bearer ${friend.accessToken}` },
    });
    const friendNotifsJson = await friendNotifs.json<{
      unread_count: number;
      items: Array<{ id: string; type: string; rig_id: string }>;
    }>();
    expect(friendNotifsJson.unread_count).toBe(1);
    expect(friendNotifsJson.items[0]?.type).toBe("reply");

    // 3. Private rig comments: friend (in circle) can comment; outsider gets 404 on GET & POST
    const outGetPriv = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privRig.id}/comments`, {
      headers: { Authorization: `Bearer ${outsider.accessToken}` },
    });
    expect(outGetPriv.status).toBe(404);

    const outPostPriv = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privRig.id}/comments`, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${outsider.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ body: "Should be blocked" }),
    });
    expect(outPostPriv.status).toBe(404);

    const privCommentRes = await SELF.fetch(`https://api.namstage.com/v1/rigs/${privRig.id}/comments`, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${friend.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ body: "Private mix note: sounds killer!" }),
    });
    expect(privCommentRes.status).toBe(201);
    const privCommentJson = await privCommentRes.json<{ comment: { id: string }; comments_count: number }>();
    expect(privCommentJson.comments_count).toBe(1);

    // Owner now has 2 unread notifications (1 public + 1 private)
    const ownerNotifs2 = await SELF.fetch("https://api.namstage.com/v1/notifications", {
      headers: { Authorization: `Bearer ${owner.accessToken}` },
    });
    const ownerNotifs2Json = await ownerNotifs2.json<{
      unread_count: number;
      items: Array<{ id: string; rig_visibility: string }>;
    }>();
    expect(ownerNotifs2Json.unread_count).toBe(2);
    expect(ownerNotifs2Json.items.some((n) => n.rig_visibility === "private")).toBe(true);

    // Mark single notification read
    const readOneRes = await SELF.fetch("https://api.namstage.com/v1/notifications/read", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${owner.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ id: ownerNotifs2Json.items[0]?.id }),
    });
    expect(readOneRes.status).toBe(200);
    expect((await readOneRes.json<{ unread_count: number }>()).unread_count).toBe(1);

    // Mark all read
    const readAllRes = await SELF.fetch("https://api.namstage.com/v1/notifications/read", {
      method: "POST",
      headers: {
        Authorization: `Bearer ${owner.accessToken}`,
        "Content-Type": "application/json",
      },
      body: JSON.stringify({ all: true }),
    });
    expect(readAllRes.status).toBe(200);
    expect((await readAllRes.json<{ unread_count: number }>()).unread_count).toBe(0);

    // Outsider cannot delete friend's public comment (403); friend can delete own comment (200)
    const outDel = await SELF.fetch(
      `https://api.namstage.com/v1/rigs/${pubRig.id}/comments/${c1Json.comment.id}`,
      {
        method: "DELETE",
        headers: { Authorization: `Bearer ${outsider.accessToken}` },
      },
    );
    expect(outDel.status).toBe(403);

    const friendDel = await SELF.fetch(
      `https://api.namstage.com/v1/rigs/${pubRig.id}/comments/${c1Json.comment.id}`,
      {
        method: "DELETE",
        headers: { Authorization: `Bearer ${friend.accessToken}` },
      },
    );
    expect(friendDel.status).toBe(200);
    expect((await friendDel.json<{ comments_count: number }>()).comments_count).toBe(1);
  });
});
