// Builds distr/zx-rgbi-config.html: src/index.html with its stylesheet and scripts inlined.
// Usage: node web/build.mjs (no packages needed)
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = dirname(fileURLToPath(import.meta.url));
const src = join(root, 'src');
const out = join(root, 'distr', 'zx-rgbi-config.html');

const read = (name) => readFileSync(join(src, name), 'utf8').trimEnd();

const html = read('index.html')
  .replace(/<link rel="stylesheet" href="([^"]+)">/g, (_, name) => `<style>\n${read(name)}\n</style>`)
  .replace(/<script src="([^"]+)"><\/script>/g, (_, name) => `<script>\n${read(name)}\n</script>`);

mkdirSync(dirname(out), { recursive: true });
writeFileSync(out, html + '\n');
console.log('Written ' + out);
