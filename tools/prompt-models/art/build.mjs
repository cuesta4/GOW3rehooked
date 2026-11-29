// SPDX-License-Identifier: GPL-2.0-or-later
import { readFile, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { gzipSync } from 'node:zlib';
import { build } from 'esbuild';

const output = resolve(process.argv[2] ?? 'tools/local/prompt-models/review');
const readLocal = name => readFile(new URL(name, import.meta.url));
const [template, font, models, bundle] = await Promise.all([
    readLocal('review.html'),
    readLocal('../../../src/ui/fonts/Cinzel-Bold.ttf'),
    readFile(resolve(output, 'models.json'), 'utf8'),
    build({
        entryPoints: [fileURLToPath(new URL('review.mjs', import.meta.url))],
        bundle: true,
        format: 'iife',
        minify: true,
        write: false,
    }),
]);
const html = template.toString()
    .replace('__FONT__', () => font.toString('base64'))
    .replace('__MODELS__', () => gzipSync(models).toString('base64'))
    .replace('__BUNDLE__', () => bundle.outputFiles[0].text.replaceAll('</script', '<\\/script'));
const path = resolve(output, 'prompts.html');
await writeFile(path, `<!doctype html><html lang="pt-BR"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Prompts 3D</title><body>${html}</body></html>`);
console.log(path);
