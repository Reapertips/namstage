import { escapeHtml, safeExternalUrl } from "./http";
import type { PublicUser, RigCategory, RigDetail, RigSummary } from "./types";

const LOGO_SVG = `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 121 24" width="112" height="22" fill="none" aria-label="NamStage">
  <g transform="translate(0, 1.5)">
    <path d="M 0.5 14 A 13.5 13.5 0 0 1 27.5 14 L 24.5 14 A 10.5 10.5 0 0 0 3.5 14 Z" fill="#5B8DEF"/>
    <path d="M 6.5 14 A 7.5 7.5 0 0 1 21.5 14 L 18.5 14 A 4.5 4.5 0 0 0 9.5 14 Z" fill="#5B8DEF"/>
    <rect x="0.5" y="17" width="27" height="3" fill="#FFFFFF"/>
  </g>
  <path d="M37.58 18.80L40.30 18.80L40.30 10.26L40.36 10.26L46.26 18.80L48.63 18.80L48.63 5.77L45.91 5.77L45.91 14.24L45.86 14.24L39.97 5.77L37.58 5.77ZM52.91 18.95C54.18 18.95 55.21 18.35 55.76 17.35L55.82 17.35L55.82 18.80L58.45 18.80L58.45 12.16C58.45 10.21 56.84 8.92 54.33 8.92C51.78 8.92 50.24 10.20 50.10 11.99L50.09 12.10L52.50 12.10L52.52 12.02C52.64 11.39 53.24 10.93 54.23 10.93C55.26 10.93 55.82 11.47 55.82 12.32L55.82 12.92L53.42 13.06C51.02 13.22 49.65 14.25 49.65 16.01L49.65 16.03C49.65 17.73 50.96 18.95 52.91 18.95ZM52.27 15.89L52.27 15.87C52.27 15.19 52.80 14.75 53.82 14.69L55.82 14.56L55.82 15.26C55.82 16.27 54.95 17.03 53.76 17.03C52.85 17.03 52.27 16.60 52.27 15.89ZM59.80 18.80L62.44 18.80L62.44 12.96C62.44 11.86 63.12 11.10 64.12 11.10C65.09 11.10 65.68 11.72 65.68 12.76L65.68 18.80L68.22 18.80L68.22 12.91C68.22 11.84 68.88 11.10 69.88 11.10C70.90 11.10 71.46 11.72 71.46 12.84L71.46 18.80L74.10 18.80L74.10 12.18C74.10 10.23 72.83 8.92 70.93 8.92C69.51 8.92 68.36 9.69 67.92 10.91L67.87 10.91C67.54 9.64 66.56 8.92 65.20 8.92C63.90 8.92 62.89 9.64 62.49 10.74L62.44 10.74L62.44 9.12L59.80 9.12Z" fill="#FFFFFF"/>
  <path d="M79.89 19.02C82.87 19.02 84.71 17.55 84.71 15.24L84.71 15.23C84.71 13.24 83.59 12.16 80.91 11.57L79.47 11.26C77.77 10.89 76.98 10.22 76.98 9.15L76.98 9.14C76.98 7.89 78.12 7.06 79.86 7.05C81.52 7.05 82.63 7.83 82.83 9.16L82.85 9.29L84.47 9.29L84.46 9.15C84.32 7.02 82.46 5.55 79.91 5.55C77.23 5.55 75.33 7.05 75.32 9.19L75.32 9.20C75.32 11.10 76.51 12.25 79.06 12.81L80.51 13.13C82.29 13.52 83.04 14.17 83.04 15.31L83.04 15.32C83.04 16.67 81.86 17.52 79.98 17.52C78.09 17.52 76.83 16.71 76.64 15.40L76.62 15.28L75.00 15.28L75.01 15.40C75.17 17.63 77.07 19.02 79.89 19.02ZM89.21 18.98C89.52 18.98 89.85 18.94 90.05 18.92L90.05 17.64C89.92 17.65 89.74 17.68 89.55 17.68C88.71 17.68 88.26 17.40 88.26 16.40L88.26 10.71L90.05 10.71L90.05 9.41L88.26 9.41L88.26 6.87L86.64 6.87L86.64 9.41L85.27 9.41L85.27 10.71L86.64 10.71L86.64 16.41C86.64 18.20 87.49 18.98 89.21 18.98ZM94.10 18.98C95.35 18.98 96.48 18.30 97.03 17.27L97.07 17.27L97.07 18.80L98.64 18.80L98.64 12.31C98.64 10.43 97.25 9.22 95.03 9.22C92.82 9.22 91.47 10.47 91.33 12.02L91.33 12.12L92.84 12.12L92.86 12.03C93.04 11.19 93.80 10.62 95.01 10.62C96.32 10.62 97.07 11.31 97.07 12.46L97.07 13.24L94.38 13.40C92.22 13.52 90.97 14.53 90.97 16.13L90.97 16.14C90.97 17.85 92.23 18.98 94.10 18.98ZM92.58 16.14L92.58 16.13C92.58 15.25 93.30 14.69 94.56 14.62L97.07 14.46L97.07 15.23C97.07 16.60 95.93 17.62 94.45 17.62C93.32 17.62 92.58 17.05 92.58 16.14ZM104.41 22.14C106.96 22.14 108.56 20.72 108.56 18.54L108.56 9.41L106.99 9.41L106.99 11.00L106.95 11.00C106.37 9.95 105.33 9.22 104.00 9.22C101.61 9.22 99.98 11.12 99.98 14.04L99.98 14.05C99.98 16.98 101.60 18.89 103.96 18.89C105.31 18.89 106.39 18.22 106.95 17.18L106.99 17.18L106.99 18.38C106.99 19.84 106.05 20.75 104.40 20.75C103.11 20.75 102.22 20.34 101.92 19.66L101.88 19.58L100.30 19.58L100.32 19.66C100.63 21.05 102.09 22.14 104.41 22.14ZM104.31 17.50C102.63 17.50 101.59 16.18 101.59 14.05L101.59 14.04C101.59 11.95 102.63 10.62 104.31 10.62C105.89 10.62 106.99 11.97 106.99 14.04L106.99 14.05C106.99 16.14 105.90 17.50 104.31 17.50ZM114.26 18.98C116.31 18.98 117.84 17.75 118.15 16.20L118.17 16.11L116.63 16.11L116.60 16.19C116.33 16.99 115.49 17.59 114.29 17.59C112.62 17.59 111.56 16.46 111.52 14.53L118.29 14.53L118.29 13.95C118.29 11.13 116.72 9.22 114.16 9.22C111.59 9.22 109.93 11.22 109.93 14.13L109.93 14.14C109.93 17.09 111.56 18.98 114.26 18.98ZM114.15 10.62C115.52 10.62 116.53 11.47 116.69 13.30L111.55 13.30C111.72 11.55 112.79 10.62 114.15 10.62Z" fill="#9A9AA2"/>
</svg>`;

const CATEGORY_META: Readonly<Record<RigCategory, { label: string; dot: string }>> = {
  dist: { label: "Distortion", dot: "#C96A6E" },
  crunch: { label: "Crunch", dot: "#C59B43" },
  lead: { label: "Lead", dot: "#6D8FE8" },
  clean: { label: "Clean", dot: "#5AA87A" },
  special: { label: "Special", dot: "#9B85C9" },
};

const BASE_CSS = `
  :root {
    --bg-deep: #131316;
    --recessed: #181716;
    --board-well: #151413;
    --canvas: #1C1B1A;
    --bar: #1F1E1D;
    --faceplate: #22211F;
    --sheet: #262624;
    --line: #363532;
    --border-subtle: rgba(255, 255, 255, 0.085);
    --border-mid: rgba(255, 255, 255, 0.16);
    --text: #F3F1EA;
    --soft: #D6D3CA;
    --muted: #9C9A91;
    --dim: #6F6D66;
    --acc-hi: #7EA0FF;
    --acc-bg: rgba(60, 107, 229, 0.20);
    --acc-border: rgba(60, 107, 229, 0.52);
    --green: #3FB26B;
    --green-bg: rgba(63, 178, 107, 0.18);
    --green-border: rgba(63, 178, 107, 0.48);
    --amber: #D4A017;
    --amber-bg: rgba(212, 160, 23, 0.16);
    --amber-border: rgba(212, 160, 23, 0.46);
    --red-text: #FF7B80;
    --red-bg: rgba(229, 72, 77, 0.18);
    --red-border: rgba(229, 72, 77, 0.48);
    --font-ui: -apple-system, BlinkMacSystemFont, "SF Pro Text", "Inter", "Segoe UI", sans-serif;
    --font-mono: ui-monospace, "SF Mono", "JetBrains Mono", Menlo, Consolas, monospace;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  html, body { background: var(--bg-deep); color: var(--text); font-family: var(--font-ui); line-height: 1.5; -webkit-font-smoothing: antialiased; }
  a { color: inherit; text-decoration: none; }
  button, input { font-family: inherit; }
  .wrap { width: 100%; max-width: 1080px; margin: 0 auto; padding: 0 24px; }
  .topbar {
    position: sticky; top: 0; z-index: 20;
    background: rgba(19, 19, 22, 0.90);
    backdrop-filter: blur(12px);
    border-bottom: 1px solid var(--border-subtle);
  }
  .topbar-inner { height: 60px; display: flex; align-items: center; justify-content: space-between; gap: 16px; }
  .topbar-links { display: flex; align-items: center; gap: 18px; font-size: 13px; color: var(--muted); }
  .topbar-links a:hover { color: var(--text); }
  .btn {
    display: inline-flex; align-items: center; justify-content: center; gap: 8px;
    height: 36px; padding: 0 14px; border-radius: 7px; font-size: 13px; font-weight: 500;
    border: 1px solid var(--border-subtle); background: var(--sheet); color: var(--text);
    cursor: pointer; transition: background 0.14s ease, border-color 0.14s ease;
  }
  .btn:hover { background: #302F2C; border-color: var(--border-mid); }
  .btn-accent { background: var(--acc-bg); border-color: var(--acc-border); color: var(--text); }
  .btn-accent:hover { background: rgba(60, 107, 229, 0.28); border-color: rgba(126, 160, 255, 0.72); }
  .btn-sm { height: 30px; padding: 0 11px; font-size: 12px; }
  .dot { width: 8px; height: 8px; border-radius: 99px; display: inline-block; flex-shrink: 0; }
  .tag {
    display: inline-flex; align-items: center; gap: 4px; height: 20px; padding: 0 7px;
    border-radius: 5px; font-size: 12px; font-weight: 500; line-height: 1;
  }
  .tag-pick { background: var(--acc-bg); border: 1px solid var(--acc-border); color: var(--acc-hi); }
  .tag-vst { background: var(--amber-bg); border: 1px solid var(--amber-border); color: var(--amber); }
  .tag-ok { background: var(--green-bg); border: 1px solid var(--green-border); color: var(--green); }
  .surface {
    background: var(--faceplate); border: 1px solid var(--line); border-radius: 11px; overflow: hidden;
  }
  .hairline { border-top: 1px solid var(--line); }
  .muted { color: var(--muted); }
  .dim { color: var(--dim); }
  .mono { font-family: var(--font-mono); }
  .avatar {
    width: 36px; height: 36px; border-radius: 99px; background: var(--sheet);
    border: 1px solid var(--border-mid); display: inline-flex; align-items: center;
    justify-content: center; font-weight: 600; font-size: 14px; color: var(--soft);
    overflow: hidden; flex-shrink: 0;
  }
  .avatar img { width: 100%; height: 100%; object-fit: cover; display: block; }
  .footer {
    margin-top: 56px; padding: 24px 0 36px; border-top: 1px solid var(--border-subtle);
    color: var(--muted); font-size: 12px;
  }
  .footer-inner { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 12px; }
  .footer a:hover { color: var(--text); }
  .grid {
    display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 12px;
  }
  @media (max-width: 960px) { .grid { grid-template-columns: repeat(2, minmax(0, 1fr)); } }
  @media (max-width: 560px) { .grid { grid-template-columns: 1fr; } }
  .rig-card {
    background: var(--faceplate); border: 1px solid var(--line); border-radius: 10px;
    overflow: hidden; display: flex; flex-direction: column;
    transition: border-color 0.14s ease, transform 0.14s ease;
  }
  .rig-card:hover { border-color: var(--border-mid); transform: translateY(-1px); }
  .rig-thumb { aspect-ratio: 16 / 9; background: var(--board-well); border-bottom: 1px solid var(--line); overflow: hidden; display: flex; align-items: center; justify-content: center; }
  .rig-thumb img { width: 100%; height: 100%; object-fit: cover; display: block; }
  .rig-card-body { padding: 10px 11px 9px; display: flex; flex-direction: column; gap: 5px; }
  .rig-title-row { display: flex; align-items: center; gap: 6px; min-width: 0; }
  .rig-title { font-size: 13px; font-weight: 600; color: var(--text); white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
  .rig-meta { display: flex; align-items: center; justify-content: space-between; font-size: 12px; color: var(--muted); }
  .rig-actions { border-top: 1px solid var(--line); background: var(--bar); padding: 7px 11px; display: flex; align-items: center; justify-content: space-between; font-size: 12px; color: var(--soft); }
  .fallback-board {
    width: 100%; height: 100%; display: flex; align-items: center; justify-content: center;
    gap: 8px; padding: 16px; background: radial-gradient(circle at 50% 0%, #242321 0%, #151413 78%);
  }
  .fb-box {
    padding: 8px 10px; border-radius: 6px; background: #262523; border: 1px solid var(--border-mid);
    font-size: 12px; color: var(--soft); font-weight: 500; white-space: nowrap;
  }
  .fb-box-amp { padding: 12px 16px; background: #2B2A27; }
`;

function renderShell(options: {
  title: string;
  description: string;
  canonicalUrl: string;
  appOrigin: string;
  ogImage?: string;
  body: string;
  extraHead?: string;
  hideChrome?: boolean;
}): string {
  const ogImg = options.ogImage ?? `${options.appOrigin}/og.png?v=3`;
  const nav = options.hideChrome
    ? ""
    : `<header class="topbar">
    <div class="wrap topbar-inner">
      <a href="${escapeHtml(options.appOrigin)}/" aria-label="NamStage Home">${LOGO_SVG}</a>
      <nav class="topbar-links">
        <a href="${escapeHtml(options.appOrigin)}/download/">Download</a>
        <a href="${escapeHtml(options.appOrigin)}/terms">Terms</a>
        <a class="btn btn-sm" href="${escapeHtml(options.appOrigin)}/download/">Get NamStage</a>
      </nav>
    </div>
  </header>`;

  const footer = options.hideChrome
    ? ""
    : `<footer class="footer">
    <div class="wrap footer-inner">
      <div>NamStage Community Rigs. Free and open source by Reapertips.</div>
      <div style="display:flex;gap:16px;">
        <a href="${escapeHtml(options.appOrigin)}/">Home</a>
        <a href="${escapeHtml(options.appOrigin)}/download/">Download</a>
        <a href="${escapeHtml(options.appOrigin)}/terms">Terms &amp; DMCA</a>
        <a href="mailto:dmca@namstage.com">dmca@namstage.com</a>
      </div>
    </div>
  </footer>`;

  return `<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1.0" />
  <title>${escapeHtml(options.title)}</title>
  <meta name="description" content="${escapeHtml(options.description)}" />
  <meta name="theme-color" content="#131316" />
  <link rel="canonical" href="${escapeHtml(options.canonicalUrl)}" />
  <link rel="icon" type="image/svg+xml" href="${escapeHtml(options.appOrigin)}/favicon.svg" />
  <meta property="og:type" content="website" />
  <meta property="og:site_name" content="NamStage" />
  <meta property="og:url" content="${escapeHtml(options.canonicalUrl)}" />
  <meta property="og:title" content="${escapeHtml(options.title)}" />
  <meta property="og:description" content="${escapeHtml(options.description)}" />
  <meta property="og:image" content="${escapeHtml(ogImg)}" />
  <meta name="twitter:card" content="summary_large_image" />
  <meta name="twitter:title" content="${escapeHtml(options.title)}" />
  <meta name="twitter:description" content="${escapeHtml(options.description)}" />
  <meta name="twitter:image" content="${escapeHtml(ogImg)}" />
  <style>${BASE_CSS}</style>
  ${options.extraHead ?? ""}
</head>
<body>
  ${nav}
  ${options.body}
  ${footer}
</body>
</html>`;
}

function renderFallbackBoard(rig: RigSummary): string {
  const items = rig.chain_summary.slice(0, 4);
  if (items.length === 0) {
    return `<div class="fallback-board"><span class="fb-box fb-box-amp">NamStage Rig</span></div>`;
  }
  const boxes = items
    .map((item) => {
      const cls = item.type === "amp" || item.type === "cab" ? "fb-box fb-box-amp" : "fb-box";
      return `<span class="${cls}">${escapeHtml(item.label)}</span>`;
    })
    .join("");
  return `<div class="fallback-board">${boxes}</div>`;
}

function renderAvatar(handle: string, avatarUrl: string): string {
  const safe = safeExternalUrl(avatarUrl);
  if (safe) {
    return `<span class="avatar"><img src="${escapeHtml(safe)}" alt="@${escapeHtml(handle)}" loading="lazy" /></span>`;
  }
  const initial = (handle[0] ?? "N").toUpperCase();
  return `<span class="avatar">${escapeHtml(initial)}</span>`;
}

function renderRigCard(rig: RigSummary, appOrigin: string): string {
  const cat = CATEGORY_META[rig.category];
  const thumb = rig.board_image_url
    ? `<img src="${escapeHtml(rig.board_image_url)}" alt="${escapeHtml(rig.title)} pedalboard" loading="lazy" />`
    : renderFallbackBoard(rig);
  const tag = rig.is_featured
    ? `<span class="tag tag-pick">Pick</span>`
    : rig.has_external_plugins
      ? `<span class="tag tag-vst">VST3</span>`
      : "";
  return `<a class="rig-card" href="${escapeHtml(appOrigin)}/rigs/${encodeURIComponent(rig.slug)}">
    <div class="rig-thumb">${thumb}</div>
    <div class="rig-card-body">
      <div class="rig-title-row">
        <span class="dot" style="background:${cat.dot}"></span>
        <span class="rig-title">${escapeHtml(rig.title)}</span>
        ${tag}
      </div>
      <div class="rig-meta">
        <span>@${escapeHtml(rig.author.handle)}</span>
        <span>${rig.downloads_count} dl &middot; ${rig.favorites_count} saved</span>
      </div>
    </div>
    <div class="rig-actions">
      <span>${escapeHtml(cat.label)}</span>
      <span style="color:var(--acc-hi);">Open Rig &rarr;</span>
    </div>
  </a>`;
}

export function renderRigPage(rig: RigDetail, appOrigin: string): string {
  const cat = CATEGORY_META[rig.category];
  const canonicalUrl = `${appOrigin}/rigs/${encodeURIComponent(rig.slug)}`;
  const deepLink = `namstage://rig/${encodeURIComponent(rig.slug)}`;
  const boardHtml = rig.board_image_url
    ? `<img src="${escapeHtml(rig.board_image_url)}" alt="${escapeHtml(rig.title)} pedalboard preview" style="width:100%;height:auto;display:block;border-radius:8px;border:1px solid var(--line);background:var(--board-well);" />`
    : `<div style="aspect-ratio:16/9;border-radius:8px;border:1px solid var(--line);overflow:hidden;">${renderFallbackBoard(rig)}</div>`;

  const chainChips = rig.chain_summary.length
    ? rig.chain_summary
        .map((c) => {
          const border = c.is_missing_risk ? "var(--amber-border)" : "var(--border-mid)";
          const bg = c.is_missing_risk ? "var(--amber-bg)" : "var(--sheet)";
          const color = c.is_missing_risk ? "var(--amber)" : c.enabled ? "var(--text)" : "var(--dim)";
          const chainTag = c.chain === "b" ? " (B)" : "";
          return `<span style="display:inline-flex;align-items:center;padding:5px 10px;border-radius:6px;border:1px solid ${border};background:${bg};color:${color};font-size:12px;">${escapeHtml(c.label + chainTag)}</span>`;
        })
        .join(`<span class="dim" style="font-size:12px;">&rarr;</span>`)
    : `<span class="muted" style="font-size:13px;">Built-in NamStage signal chain</span>`;

  const t3kRows = rig.tone3000_refs.length
    ? rig.tone3000_refs
        .map(
          (r) => `<div style="display:flex;align-items:center;justify-content:space-between;gap:12px;padding:9px 0;border-top:1px solid var(--line);">
        <div>
          <div style="font-size:13px;font-weight:500;">${escapeHtml(r.title)}</div>
          <div class="muted" style="font-size:12px;">TONE3000 capture${r.creator ? ` by ${escapeHtml(r.creator)}` : ""}${r.gear ? ` &middot; ${escapeHtml(r.gear)}` : ""}</div>
        </div>
        <a class="btn btn-sm" href="https://www.tone3000.com/tones/${encodeURIComponent(r.tone_id)}" target="_blank" rel="noopener">View</a>
      </div>`,
        )
        .join("")
    : `<div style="padding:9px 0;border-top:1px solid var(--line);font-size:13px;" class="muted">100% built-in NamStage DSP and factory assets. No external downloads required.</div>`;

  const extRows = rig.external_plugins
    .map(
      (p) => `<div style="display:flex;align-items:center;justify-content:space-between;gap:12px;padding:9px 0;border-top:1px solid var(--line);">
      <div>
        <div style="font-size:13px;font-weight:500;color:var(--amber);">${escapeHtml(p.name)}</div>
        <div class="muted" style="font-size:12px;">Optional ${escapeHtml(p.format.toUpperCase())}${p.vendor ? ` by ${escapeHtml(p.vendor)}` : ""}. Loads bypassed safely if not installed.</div>
      </div>
      <span class="tag tag-vst">${escapeHtml(p.format.toUpperCase())}</span>
    </div>`,
    )
    .join("");

  const authorBadge = rig.author.is_verified ? `<span class="tag tag-pick">Reapertips</span>` : "";

  const body = `<main class="wrap" style="padding-top:28px;">
    <div class="surface" style="display:grid;grid-template-columns:minmax(0,1.4fr) minmax(0,1fr);">
      <div style="padding:20px;border-right:1px solid var(--line);display:flex;flex-direction:column;gap:16px;">
        ${boardHtml}
        <div>
          <div class="muted" style="font-size:12px;margin-bottom:8px;">Signal Chain</div>
          <div style="display:flex;flex-wrap:wrap;align-items:center;gap:6px;">${chainChips}</div>
        </div>
        ${rig.note ? `<div class="hairline" style="padding-top:14px;"><div class="muted" style="font-size:12px;margin-bottom:4px;">Creator Note</div><p style="font-size:14px;color:var(--soft);">${escapeHtml(rig.note)}</p></div>` : ""}
        ${rig.gear_meta ? `<div class="muted" style="font-size:12px;">Gear: <span style="color:var(--soft);">${escapeHtml(rig.gear_meta)}</span></div>` : ""}
      </div>
      <div style="padding:20px;display:flex;flex-direction:column;gap:16px;">
        <div>
          <div style="display:flex;flex-wrap:wrap;align-items:center;gap:8px;margin-bottom:8px;">
            <span class="dot" style="background:${cat.dot}"></span>
            <span class="muted" style="font-size:12px;">${escapeHtml(cat.label)}</span>
            ${rig.is_featured ? `<span class="tag tag-pick">Pick</span>` : ""}
            ${rig.has_external_plugins ? `<span class="tag tag-vst">VST3 / AU</span>` : `<span class="tag tag-ok">Native</span>`}
          </div>
          <h1 style="font-size:24px;line-height:1.2;letter-spacing:-0.02em;">${escapeHtml(rig.title)}</h1>
          <div class="muted" style="font-size:13px;margin-top:6px;">${rig.downloads_count} downloads &middot; ${rig.favorites_count} favorites &middot; NamStage ${escapeHtml(rig.namstage_min_version)}+</div>
        </div>
        <a href="${escapeHtml(appOrigin)}/@${encodeURIComponent(rig.author.handle)}" style="display:flex;align-items:center;gap:10px;padding:10px 0;border-top:1px solid var(--line);border-bottom:1px solid var(--line);">
          ${renderAvatar(rig.author.handle, rig.author.avatar_url)}
          <div>
            <div style="display:flex;align-items:center;gap:6px;font-size:13px;font-weight:600;">${escapeHtml(rig.author.display_name)} ${authorBadge}</div>
            <div class="muted" style="font-size:12px;">@${escapeHtml(rig.author.handle)}</div>
          </div>
        </a>
        <div style="display:flex;flex-wrap:wrap;gap:8px;">
          <a class="btn btn-accent" style="flex:1;" href="${escapeHtml(deepLink)}">Open in NamStage</a>
          <button class="btn" type="button" id="copy-link-btn">Copy Link</button>
        </div>
        <div style="font-size:12px;" class="muted">
          No NamStage yet? <a href="${escapeHtml(appOrigin)}/download/" style="color:var(--acc-hi);">Download free for macOS, Windows &amp; Linux</a>.
        </div>
        <div>
          <div class="muted" style="font-size:12px;margin-bottom:4px;">Chain &amp; Linked Assets</div>
          ${t3kRows}
          ${extRows}
        </div>
      </div>
    </div>
  </main>
  <script>
    const btn = document.getElementById("copy-link-btn");
    if (btn) {
      btn.addEventListener("click", async () => {
        try {
          await navigator.clipboard.writeText(window.location.href);
          btn.textContent = "Copied";
          setTimeout(() => { btn.textContent = "Copy Link"; }, 1800);
        } catch {
          btn.textContent = "Copy failed";
        }
      });
    }
  </script>
  <style>
    @media (max-width: 820px) {
      main .surface { grid-template-columns: 1fr !important; }
      main .surface > div:first-child { border-right: none !important; border-bottom: 1px solid var(--line); }
    }
  </style>`;

  return renderShell({
    title: `${rig.title} by @${rig.author.handle} | NamStage Community`,
    description: rig.note || `${cat.label} guitar rig for NamStage created by @${rig.author.handle}.`,
    canonicalUrl,
    appOrigin,
    ogImage: rig.board_image_url || undefined,
    body,
  });
}

export function renderProfilePage(options: {
  user: PublicUser;
  rigs: RigSummary[];
  stats: { rigs_count: number; total_downloads: number; total_favorites: number };
  page: number;
  pageSize: number;
  total: number;
  appOrigin: string;
}): string {
  const { user, rigs, stats, page, pageSize, total, appOrigin } = options;
  const canonicalUrl = `${appOrigin}/@${encodeURIComponent(user.handle)}`;
  const website = safeExternalUrl(user.website_url);
  const youtube = safeExternalUrl(user.youtube_url);
  const instagram = safeExternalUrl(user.instagram_url);
  const socialLinksHtml = [
    website
      ? `<a class="btn btn-sm" href="${escapeHtml(website)}" target="_blank" rel="noopener noreferrer" aria-label="Website" style="gap:6px;"><svg width="13" height="13" viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4"><circle cx="8" cy="8" r="6"/><ellipse cx="8" cy="8" rx="2.8" ry="6"/><line x1="2" y1="8" x2="14" y2="8"/></svg>Website</a>`
      : "",
    youtube
      ? `<a class="btn btn-sm" href="${escapeHtml(youtube)}" target="_blank" rel="noopener noreferrer" aria-label="YouTube" style="gap:6px;"><svg width="14" height="14" viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4"><rect x="1.5" y="3.5" width="13" height="9" rx="2.5"/><polygon points="6.6,5.8 10.6,8 6.6,10.2" fill="currentColor" stroke="none"/></svg>YouTube</a>`
      : "",
    instagram
      ? `<a class="btn btn-sm" href="${escapeHtml(instagram)}" target="_blank" rel="noopener noreferrer" aria-label="Instagram" style="gap:6px;"><svg width="13" height="13" viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4"><rect x="2" y="2" width="12" height="12" rx="3.4"/><circle cx="8" cy="8" r="2.7"/><circle cx="11.4" cy="4.6" r="0.8" fill="currentColor" stroke="none"/></svg>Instagram</a>`
      : "",
  ]
    .filter(Boolean)
    .join("");
  const totalPages = Math.max(1, Math.ceil(total / pageSize));
  const clampedPage = Math.max(1, Math.min(page, totalPages));
  const cards = rigs.length
    ? `<div class="grid" style="margin-top:18px;">${rigs.map((r) => renderRigCard(r, appOrigin)).join("")}</div>`
    : `<div class="surface muted" style="margin-top:18px;padding:32px;text-align:center;">No published rigs yet.</div>`;

  const pagination =
    totalPages > 1
      ? `<div style="display:flex;align-items:center;justify-content:center;gap:10px;margin-top:22px;">
        ${clampedPage > 1 ? `<a class="btn btn-sm" href="${escapeHtml(canonicalUrl)}?page=${clampedPage - 1}">Previous</a>` : ""}
        <span class="muted" style="font-size:12px;">Page ${clampedPage} of ${totalPages}</span>
        ${clampedPage < totalPages ? `<a class="btn btn-sm" href="${escapeHtml(canonicalUrl)}?page=${clampedPage + 1}">Next</a>` : ""}
      </div>`
      : "";

  const body = `<main class="wrap" style="padding-top:28px;">
    <section class="surface" style="padding:20px 22px;display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:20px;">
      <div style="display:flex;align-items:center;gap:14px;min-width:0;">
        <div style="width:54px;height:54px;flex-shrink:0;">${renderAvatar(user.handle, user.avatar_url).replace('class="avatar"', 'class="avatar" style="width:54px;height:54px;font-size:20px;"')}</div>
        <div>
          <div style="display:flex;align-items:center;gap:8px;flex-wrap:wrap;">
            <h1 style="font-size:20px;letter-spacing:-0.02em;">${escapeHtml(user.display_name)}</h1>
            ${user.is_verified ? `<span class="tag tag-pick">Reapertips</span>` : ""}
          </div>
          <div class="muted" style="font-size:13px;">@${escapeHtml(user.handle)}</div>
          ${user.bio ? `<p style="font-size:13px;color:var(--soft);margin-top:6px;max-width:520px;">${escapeHtml(user.bio)}</p>` : ""}
          ${socialLinksHtml ? `<div style="display:flex;flex-wrap:wrap;gap:8px;margin-top:10px;">${socialLinksHtml}</div>` : ""}
        </div>
      </div>
      <div style="display:flex;gap:24px;">
        <div><div style="font-size:18px;font-weight:600;">${stats.rigs_count}</div><div class="muted" style="font-size:12px;">Rigs</div></div>
        <div><div style="font-size:18px;font-weight:600;">${stats.total_downloads}</div><div class="muted" style="font-size:12px;">Downloads</div></div>
        <div><div style="font-size:18px;font-weight:600;">${stats.total_favorites}</div><div class="muted" style="font-size:12px;">Favorites</div></div>
      </div>
    </section>
    <div style="margin-top:20px;font-size:13px;font-weight:600;color:var(--soft);border-bottom:1px solid var(--line);padding-bottom:8px;">Published Rigs</div>
    ${cards}
    ${pagination}
  </main>`;

  return renderShell({
    title: `${user.display_name} (@${user.handle}) | NamStage Community`,
    description: user.bio || `Guitar rigs shared by @${user.handle} on NamStage Community.`,
    canonicalUrl,
    appOrigin,
    body,
  });
}

export function renderTermsPage(appOrigin: string): string {
  const canonicalUrl = `${appOrigin}/terms`;
  const body = `<main class="wrap" style="padding-top:28px;max-width:780px;">
    <article class="surface" style="padding:26px 28px;display:flex;flex-direction:column;gap:18px;">
      <div>
        <h1 style="font-size:24px;letter-spacing:-0.02em;">Community Terms &amp; DMCA Policy</h1>
        <p class="muted" style="font-size:13px;margin-top:4px;">Last updated December 19, 2026</p>
      </div>
      <section class="hairline" style="padding-top:16px;">
        <h2 style="font-size:16px;margin-bottom:6px;">1. Zero Third-Party Audio Hosting</h2>
        <p style="font-size:14px;color:var(--soft);">NamStage Community only hosts rig parameter JSON and generated pedalboard PNG thumbnails. No third-party <span class="mono">.nam</span> neural captures, <span class="mono">.wav</span> impulse responses, or plugin binaries are ever uploaded to or redistributed by our servers.</p>
      </section>
      <section class="hairline" style="padding-top:16px;">
        <h2 style="font-size:16px;margin-bottom:6px;">2. Allowed Rig Assets</h2>
        <p style="font-size:14px;color:var(--soft);">Published rigs may reference built-in NamStage DSP and <span class="mono">factory://</span> assets, linked public TONE3000 captures (resolved directly from TONE3000 by each user), and optional external VST3/AU plugin metadata with local filesystem paths stripped.</p>
      </section>
      <section class="hairline" style="padding-top:16px;">
        <h2 style="font-size:16px;margin-bottom:6px;">3. Moderation &amp; Safety</h2>
        <p style="font-size:14px;color:var(--soft);">Community members may report rigs that violate copyright, contain abusive text, or reference disallowed material. Rigs reaching 3 unique reports are automatically hidden pending review. Repeated abuse may result in account suspension.</p>
      </section>
      <section class="hairline" style="padding-top:16px;">
        <h2 style="font-size:16px;margin-bottom:6px;">4. DMCA Takedown Requests</h2>
        <p style="font-size:14px;color:var(--soft);">If you believe content on NamStage Community infringes your copyright, send a notice with the rig URL, proof of ownership, and your contact information to <a href="mailto:dmca@namstage.com" style="color:var(--acc-hi);">dmca@namstage.com</a>. Verified requests are removed promptly.</p>
      </section>
      <section class="hairline" style="padding-top:16px;">
        <h2 style="font-size:16px;margin-bottom:6px;">5. Account Data</h2>
        <p style="font-size:14px;color:var(--soft);">Sign-in is passwordless via Google OAuth or a one-time 6-digit email code. We never store passwords. You may request account or rig deletion by emailing <a href="mailto:dmca@namstage.com" style="color:var(--acc-hi);">dmca@namstage.com</a>.</p>
      </section>
    </article>
  </main>`;

  return renderShell({
    title: "Terms & DMCA Policy | NamStage Community",
    description: "Copyright rules, allowed assets, moderation, and DMCA contact for NamStage Community Rigs.",
    canonicalUrl,
    appOrigin,
    body,
  });
}

export function renderAuthPage(options: {
  flowId: string;
  csrfToken: string;
  turnstileSiteKey: string;
  googleEnabled: boolean;
  appOrigin: string;
  initialStep?: "signin" | "handle" | "error";
  initialError?: string;
  suggestedHandle?: string;
}): string {
  const turnstileScript = options.turnstileSiteKey
    ? `<script src="https://challenges.cloudflare.com/turnstile/v0/api.js" async defer></script>`
    : "";
  const turnstileWidget = options.turnstileSiteKey
    ? `<div class="cf-turnstile" data-sitekey="${escapeHtml(options.turnstileSiteKey)}" data-theme="dark" style="margin-top:4px;"></div>`
    : "";

  const googleBtn = options.googleEnabled
    ? `<a class="btn" id="google-btn" style="width:100%;height:38px;" href="/v1/auth/google?flow=${encodeURIComponent(options.flowId)}">Continue with Google</a>`
    : `<button class="btn" type="button" disabled style="width:100%;height:38px;opacity:0.5;cursor:not-allowed;">Google Sign-In Unavailable</button>`;

  const configJson = JSON.stringify({
    flowId: options.flowId,
    csrfToken: options.csrfToken,
    initialStep: options.initialStep ?? "signin",
    initialError: options.initialError ?? "",
    suggestedHandle: options.suggestedHandle ?? "",
    hasTurnstile: Boolean(options.turnstileSiteKey),
  }).replace(/</g, "\\u003c");

  const body = `<main style="min-height:100vh;display:flex;align-items:center;justify-content:center;padding:24px;">
    <section class="surface" style="width:100%;max-width:404px;padding:24px 24px 22px;">
      <div style="display:flex;align-items:center;justify-content:space-between;margin-bottom:16px;">
        ${LOGO_SVG}
        <span class="muted" style="font-size:12px;">Community</span>
      </div>
      <h1 id="auth-heading" style="font-size:19px;letter-spacing:-0.015em;margin-bottom:4px;">Sign in to NamStage</h1>
      <p id="auth-sub" class="muted" style="font-size:13px;margin-bottom:18px;">Publish rigs and sync favorites with zero passwords.</p>

      <div id="auth-error" style="display:none;margin-bottom:14px;padding:9px 11px;border-radius:7px;background:var(--red-bg);border:1px solid var(--red-border);color:var(--red-text);font-size:12px;"></div>
      <div id="auth-info" style="display:none;margin-bottom:14px;padding:9px 11px;border-radius:7px;background:var(--acc-bg);border:1px solid var(--acc-border);color:var(--text);font-size:12px;"></div>

      <div id="step-signin" style="display:flex;flex-direction:column;gap:12px;">
        ${googleBtn}
        <div style="display:flex;align-items:center;gap:10px;color:var(--dim);font-size:12px;">
          <span style="flex:1;height:1px;background:var(--line);"></span>
          <span>or email code</span>
          <span style="flex:1;height:1px;background:var(--line);"></span>
        </div>
        <form id="email-send-form" style="display:flex;flex-direction:column;gap:10px;">
          <input id="email-input" type="email" autocomplete="email" placeholder="you@example.com" required
            style="height:36px;padding:0 11px;border-radius:7px;border:1px solid var(--line);background:var(--recessed);color:var(--text);font-size:13px;outline:none;" />
          ${turnstileWidget}
          <button class="btn btn-accent" type="submit" id="send-code-btn" style="height:36px;">Send 6-Digit Code</button>
        </form>
      </div>

      <form id="step-code" style="display:none;flex-direction:column;gap:10px;">
        <p class="muted" style="font-size:12px;">Enter the 6-digit code sent to <strong id="code-email-label" style="color:var(--text);"></strong>. Expires in 10 minutes.</p>
        <input id="code-input" type="text" inputmode="numeric" maxlength="6" pattern="[0-9]{6}" autocomplete="one-time-code" placeholder="000000" required
          class="mono" style="height:40px;padding:0 12px;border-radius:7px;border:1px solid var(--line);background:var(--recessed);color:var(--text);font-size:18px;letter-spacing:0.25em;text-align:center;outline:none;" />
        <button class="btn btn-accent" type="submit" id="verify-code-btn" style="height:36px;">Verify Code</button>
        <button class="btn" type="button" id="back-to-email-btn" style="height:32px;font-size:12px;">Use another email</button>
      </form>

      <form id="step-handle" style="display:none;flex-direction:column;gap:10px;">
        <p class="muted" style="font-size:12px;">Pick your public handle for rig credits and <span class="mono">namstage.com/@handle</span>.</p>
        <div style="display:flex;align-items:center;border-radius:7px;border:1px solid var(--line);background:var(--recessed);padding-left:11px;">
          <span class="dim mono" style="font-size:13px;">@</span>
          <input id="handle-input" type="text" minlength="3" maxlength="24" placeholder="yourhandle" required
            class="mono" style="flex:1;height:36px;padding:0 10px 0 4px;border:none;background:transparent;color:var(--text);font-size:13px;outline:none;" />
        </div>
        <button class="btn btn-accent" type="submit" id="save-handle-btn" style="height:36px;">Finish &amp; Return to NamStage</button>
      </form>

      <div class="hairline" style="margin-top:18px;padding-top:12px;font-size:12px;color:var(--dim);text-align:center;">
        By continuing, you agree to the <a href="${escapeHtml(options.appOrigin)}/terms" target="_blank" rel="noopener" style="color:var(--muted);text-decoration:underline;">Terms &amp; DMCA Policy</a>.
      </div>
    </section>
  </main>
  <script>
    const CFG = ${configJson};
    const errBox = document.getElementById("auth-error");
    const infoBox = document.getElementById("auth-info");
    const stepSignin = document.getElementById("step-signin");
    const stepCode = document.getElementById("step-code");
    const stepHandle = document.getElementById("step-handle");
    const heading = document.getElementById("auth-heading");
    const sub = document.getElementById("auth-sub");
    const emailInput = document.getElementById("email-input");
    const codeInput = document.getElementById("code-input");
    const handleInput = document.getElementById("handle-input");
    const codeEmailLabel = document.getElementById("code-email-label");

    function showError(msg) {
      infoBox.style.display = "none";
      if (!msg) { errBox.style.display = "none"; return; }
      errBox.textContent = msg;
      errBox.style.display = "block";
    }
    function showInfo(msg) {
      errBox.style.display = "none";
      infoBox.textContent = msg;
      infoBox.style.display = "block";
    }
    function resetTurnstile() {
      try {
        if (window.turnstile && typeof window.turnstile.reset === "function") {
          window.turnstile.reset();
        }
      } catch {}
    }
    function showStep(name) {
      stepSignin.style.display = name === "signin" ? "flex" : "none";
      stepCode.style.display = name === "code" ? "flex" : "none";
      stepHandle.style.display = name === "handle" ? "flex" : "none";
      if (name === "error") {
        heading.textContent = "Sign-in unavailable";
        sub.textContent = "Close this tab and start sign-in again from NamStage.";
      } else if (name === "handle") {
        heading.textContent = "Choose your handle";
        sub.textContent = "One quick step before returning to NamStage.";
        if (CFG.suggestedHandle && !handleInput.value) {
          handleInput.value = CFG.suggestedHandle;
        }
      } else if (name === "code") {
        heading.textContent = "Check your email";
        sub.textContent = "Enter the 6-digit verification code.";
      } else {
        heading.textContent = "Sign in to NamStage";
        sub.textContent = "Publish rigs and sync favorites with zero passwords.";
      }
    }
    if (CFG.initialError) showError(CFG.initialError);
    if (CFG.initialStep === "handle") showStep("handle");
    else if (CFG.initialStep === "error") showStep("error");

    document.getElementById("email-send-form").addEventListener("submit", async (e) => {
      e.preventDefault();
      showError("");
      const btn = document.getElementById("send-code-btn");
      btn.disabled = true;
      const email = emailInput.value.trim();
      const tsField = document.querySelector('input[name="cf-turnstile-response"]');
      const turnstile_token = tsField ? tsField.value : "";
      try {
        const res = await fetch("/v1/auth/email/send", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ flow_id: CFG.flowId, csrf_token: CFG.csrfToken, email, turnstile_token }),
        });
        const data = await res.json();
        if (!res.ok) {
          showError(data.message || "Could not send verification code.");
          resetTurnstile();
          return;
        }
        codeEmailLabel.textContent = email;
        showStep("code");
        showInfo("Code sent. Check your inbox.");
        codeInput.focus();
      } catch {
        showError("Network error. Please retry.");
        resetTurnstile();
      } finally {
        btn.disabled = false;
      }
    });

    document.getElementById("back-to-email-btn").addEventListener("click", () => {
      showError("");
      infoBox.style.display = "none";
      showStep("signin");
      resetTurnstile();
    });

    document.getElementById("step-code").addEventListener("submit", async (e) => {
      e.preventDefault();
      showError("");
      const btn = document.getElementById("verify-code-btn");
      btn.disabled = true;
      try {
        const res = await fetch("/v1/auth/email/verify", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({
            flow_id: CFG.flowId,
            csrf_token: CFG.csrfToken,
            email: emailInput.value.trim(),
            code: codeInput.value.trim(),
          }),
        });
        const data = await res.json();
        if (!res.ok) {
          showError(data.message || "Invalid verification code.");
          return;
        }
        if (data.status === "needs_handle") {
          CFG.suggestedHandle = data.suggested_handle || "";
          showInfo("");
          infoBox.style.display = "none";
          showStep("handle");
          handleInput.focus();
          return;
        }
        if (data.redirect_url) {
          window.location.href = data.redirect_url;
        }
      } catch {
        showError("Network error. Please retry.");
      } finally {
        btn.disabled = false;
      }
    });

    document.getElementById("step-handle").addEventListener("submit", async (e) => {
      e.preventDefault();
      showError("");
      const btn = document.getElementById("save-handle-btn");
      btn.disabled = true;
      try {
        const res = await fetch("/v1/auth/handle", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({
            flow_id: CFG.flowId,
            csrf_token: CFG.csrfToken,
            handle: handleInput.value.trim(),
          }),
        });
        const data = await res.json();
        if (!res.ok) {
          showError(data.message || "Could not save handle.");
          return;
        }
        if (data.redirect_url) {
          window.location.href = data.redirect_url;
        }
      } catch {
        showError("Network error. Please retry.");
      } finally {
        btn.disabled = false;
      }
    });
  </script>`;

  return renderShell({
    title: "Sign In | NamStage Community",
    description: "Passwordless sign-in for NamStage Community Rigs.",
    canonicalUrl: `${options.appOrigin}/signin`,
    appOrigin: options.appOrigin,
    body,
    extraHead: turnstileScript,
    hideChrome: true,
  });
}

export function renderNotFoundPage(message: string, appOrigin: string): string {
  const body = `<main class="wrap" style="padding-top:64px;max-width:520px;">
    <div class="surface" style="padding:32px;text-align:center;display:flex;flex-direction:column;gap:12px;align-items:center;">
      <h1 style="font-size:22px;">Not Found</h1>
      <p class="muted" style="font-size:14px;">${escapeHtml(message)}</p>
      <a class="btn btn-accent" href="${escapeHtml(appOrigin)}/">Back to NamStage</a>
    </div>
  </main>`;
  return renderShell({
    title: "Not Found | NamStage Community",
    description: "The requested NamStage Community page could not be found.",
    canonicalUrl: `${appOrigin}/`,
    appOrigin,
    body,
  });
}
