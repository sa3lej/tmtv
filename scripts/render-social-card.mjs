// Render site/public/social-card.svg to site/public/social-card.png (1200x630) with
// the self-hosted IBM Plex fonts. Local only; needs Playwright (npx playwright).
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import path from 'node:path';
const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || 'playwright');

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../site/public');
const font = (file) => `url("data:font/woff2;base64,${readFileSync(path.join(root, 'fonts', file)).toString('base64')}") format("woff2")`;
const svg = readFileSync(path.join(root, 'social-card.svg'), 'utf8');
const html = `<!doctype html><html><head><style>
@font-face { font-family: "IBM Plex Sans"; font-weight: 400; src: ${font('ibm-plex-sans-latin-400-normal.woff2')}; }
@font-face { font-family: "IBM Plex Sans"; font-weight: 600; src: ${font('ibm-plex-sans-latin-600-normal.woff2')}; }
@font-face { font-family: "IBM Plex Mono"; font-weight: 400; src: ${font('ibm-plex-mono-latin-400-normal.woff2')}; }
html, body { margin: 0; } svg { display: block; }
</style></head><body>${svg}</body></html>`;

const browser = await chromium.launch();
const page = await browser.newPage({ viewport: { width: 1200, height: 630 } });
await page.setContent(html);
await page.evaluate(() => document.fonts.ready);
const missing = await page.evaluate(() => ['400 20px "IBM Plex Sans"', '600 20px "IBM Plex Sans"', '400 20px "IBM Plex Mono"'].filter((f) => !document.fonts.check(f)));
if (missing.length) throw new Error(`Fonts not loaded: ${missing.join(', ')}`);
await page.screenshot({ path: path.join(root, 'social-card.png'), clip: { x: 0, y: 0, width: 1200, height: 630 } });
await browser.close();
console.log('Wrote site/public/social-card.png');
