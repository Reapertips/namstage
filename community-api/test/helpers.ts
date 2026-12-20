import { env, SELF } from "cloudflare:test";

const CRC_TABLE = (() => {
  const table = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) {
      c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    }
    table[i] = c >>> 0;
  }
  return table;
})();

function crc32(bytes: Uint8Array): number {
  let c = 0xffffffff;
  for (let i = 0; i < bytes.length; i++) {
    c = (CRC_TABLE[(c ^ (bytes[i] ?? 0)) & 0xff] ?? 0) ^ (c >>> 8);
  }
  return (c ^ 0xffffffff) >>> 0;
}

function pngChunk(type: string, data: Uint8Array): Uint8Array {
  const out = new Uint8Array(4 + 4 + data.length + 4);
  const view = new DataView(out.buffer);
  view.setUint32(0, data.length, false);
  for (let i = 0; i < 4; i++) {
    out[4 + i] = type.charCodeAt(i);
  }
  out.set(data, 8);
  const crc = crc32(out.subarray(4, 8 + data.length));
  view.setUint32(8 + data.length, crc, false);
  return out;
}

export function makeValidPng(width = 640, height = 360, extraIdatBytes = 16): Uint8Array {
  const sig = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  const ihdrData = new Uint8Array(13);
  const ihdrView = new DataView(ihdrData.buffer);
  ihdrView.setUint32(0, width, false);
  ihdrView.setUint32(4, height, false);
  ihdrData[8] = 8; // bit depth
  ihdrData[9] = 6; // RGBA
  ihdrData[10] = 0; // compression
  ihdrData[11] = 0; // filter
  ihdrData[12] = 0; // interlace

  const ihdr = pngChunk("IHDR", ihdrData);
  const idat = pngChunk("IDAT", new Uint8Array(extraIdatBytes));
  const iend = pngChunk("IEND", new Uint8Array(0));

  const out = new Uint8Array(sig.length + ihdr.length + idat.length + iend.length);
  let off = 0;
  out.set(sig, off);
  off += sig.length;
  out.set(ihdr, off);
  off += ihdr.length;
  out.set(idat, off);
  off += idat.length;
  out.set(iend, off);
  return out;
}

export function bytesToBase64(bytes: Uint8Array): string {
  let bin = "";
  const chunk = 8192;
  for (let i = 0; i < bytes.length; i += chunk) {
    const slice = bytes.subarray(i, i + chunk);
    for (let j = 0; j < slice.length; j++) {
      bin += String.fromCharCode(slice[j] ?? 0);
    }
  }
  return btoa(bin);
}

function bytesToBase64Url(bytes: Uint8Array): string {
  return bytesToBase64(bytes).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/g, "");
}

export async function makePkcePair(): Promise<{ verifier: string; challenge: string }> {
  const rand = new Uint8Array(48);
  crypto.getRandomValues(rand);
  const verifier = bytesToBase64Url(rand);
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(verifier));
  const challenge = bytesToBase64Url(new Uint8Array(digest));
  return { verifier, challenge };
}

export function extractAuthCfg(html: string): {
  flowId: string;
  csrfToken: string;
  initialStep: string;
  suggestedHandle: string;
} {
  const match = html.match(/const CFG = (\{.*?\});/s);
  if (!match?.[1]) {
    throw new Error("Could not find CFG block in auth page HTML");
  }
  return JSON.parse(match[1]) as {
    flowId: string;
    csrfToken: string;
    initialStep: string;
    suggestedHandle: string;
  };
}

export function makeFactoryPreset(overrides?: Record<string, unknown>): Record<string, unknown> {
  return {
    version: 4,
    schema_version: 2,
    amp_model_id: "rt-lead-5150",
    cab_a_ir_id: "rt-v30-sm57",
    cab_b_ir_id: "rt-v30-r121",
    comp_nam_path: "",
    drive_nam_path: "",
    nam_model_path: "factory://amps/rt-lead-5150",
    cab_a_ir_path: "factory://irs/rt-v30-sm57",
    cab_b_ir_path: "factory://irs/rt-v30-r121",
    reverb_ir_path: "",
    params: { gain: 68, bass: 5.5, mid: 6.0, treble: 6.5 },
    chain: [
      { type: "drive", enabled: true, mode: 0, params: { drive: 30, tone: 55, level: 2 } },
      {
        type: "core",
        amp: { type: "amp", enabled: true, custom_path: "factory://amps/rt-lead-5150" },
        cab: { type: "cab", enabled: true, custom_path: "factory://irs/rt-v30-sm57" },
      },
      { type: "delay", enabled: true, mode: 1, params: { mix: 22, time: 380 } },
    ],
    ...overrides,
  };
}

export async function resetDb(): Promise<void> {
  await env.DB.batch([
    env.DB.prepare("DELETE FROM download_events"),
    env.DB.prepare("DELETE FROM reports"),
    env.DB.prepare("DELETE FROM favorites"),
    env.DB.prepare("DELETE FROM rigs"),
    env.DB.prepare("DELETE FROM email_codes"),
    env.DB.prepare("DELETE FROM auth_flows"),
    env.DB.prepare("DELETE FROM sessions"),
    env.DB.prepare("DELETE FROM users"),
  ]);
}

export async function authUserViaEmail(
  email: string,
  handle: string,
  ip = "198.51.100.10",
): Promise<{
  accessToken: string;
  refreshToken: string;
  userId: string;
  handle: string;
}> {
  const { verifier, challenge } = await makePkcePair();
  const redirectUri = "http://127.0.0.1:41234/callback";
  const state = "test-state-123";

  const startRes = await SELF.fetch(
    `https://api.namstage.com/v1/auth/start?redirect_uri=${encodeURIComponent(redirectUri)}&code_challenge=${encodeURIComponent(challenge)}&code_challenge_method=S256&state=${state}`,
  );
  if (startRes.status !== 200) {
    throw new Error(`auth/start failed: ${startRes.status}`);
  }
  const cfg = extractAuthCfg(await startRes.text());

  const sendRes = await SELF.fetch("https://api.namstage.com/v1/auth/email/send", {
    method: "POST",
    headers: { "Content-Type": "application/json", "CF-Connecting-IP": ip },
    body: JSON.stringify({
      flow_id: cfg.flowId,
      csrf_token: cfg.csrfToken,
      email,
      turnstile_token: "ok-token",
    }),
  });
  const sendData = (await sendRes.json()) as { ok?: boolean; dev_code?: string; message?: string };
  if (sendRes.status !== 200 || !sendData.dev_code) {
    throw new Error(`auth/email/send failed: ${sendRes.status} ${JSON.stringify(sendData)}`);
  }

  const verifyRes = await SELF.fetch("https://api.namstage.com/v1/auth/email/verify", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      flow_id: cfg.flowId,
      csrf_token: cfg.csrfToken,
      email,
      code: sendData.dev_code,
    }),
  });
  const verifyData = (await verifyRes.json()) as {
    status: string;
    redirect_url?: string;
    message?: string;
  };
  if (verifyRes.status !== 200) {
    throw new Error(`auth/email/verify failed: ${verifyRes.status} ${JSON.stringify(verifyData)}`);
  }

  let redirectUrl = verifyData.redirect_url;
  if (verifyData.status === "needs_handle") {
    const handleRes = await SELF.fetch("https://api.namstage.com/v1/auth/handle", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        flow_id: cfg.flowId,
        csrf_token: cfg.csrfToken,
        handle,
      }),
    });
    const handleData = (await handleRes.json()) as { redirect_url?: string; message?: string };
    if (handleRes.status !== 200 || !handleData.redirect_url) {
      throw new Error(`auth/handle failed: ${handleRes.status} ${JSON.stringify(handleData)}`);
    }
    redirectUrl = handleData.redirect_url;
  }

  const parsedRedirect = new URL(redirectUrl ?? "");
  const authCode = parsedRedirect.searchParams.get("code") ?? "";
  const tokenRes = await SELF.fetch("https://api.namstage.com/v1/auth/token", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      code: authCode,
      code_verifier: verifier,
      redirect_uri: redirectUri,
    }),
  });
  const tokenData = (await tokenRes.json()) as {
    access_token: string;
    refresh_token: string;
    user: { id: string; handle: string };
  };
  if (tokenRes.status !== 200) {
    throw new Error(`auth/token failed: ${tokenRes.status}`);
  }
  return {
    accessToken: tokenData.access_token,
    refreshToken: tokenData.refresh_token,
    userId: tokenData.user.id,
    handle: tokenData.user.handle,
  };
}
