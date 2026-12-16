/*
 * copyright 2019-2026 dstrn
 * licensed under the apache license, version 2.0
 * https://www.apache.org/licenses/LICENSE-2.0
 */

import { createRequire } from 'module';
import path from 'path';
import { fileURLToPath } from 'url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const require = createRequire(import.meta.url);

const abi = process.versions.modules;
const platform = process.platform;
const arch = process.arch;

const supportedPlatforms = ['darwin', 'linux', 'win32'];
const supportedArch = ['arm64', 'x64'];
const isSupportedTarget = supportedPlatforms.includes(platform) && supportedArch.includes(arch) && (platform !== 'win32' || arch === 'x64');
if (!isSupportedTarget) {
  throw new Error(`[dframework-binaries] platform "${platform}-${arch}" is not supported by the native transport addon (supported: darwin arm64/x64, linux arm64/x64 glibc, win32 x64 only; musl targets must build from source)`);
}

const file = path.join(__dirname, 'dist', `dfws_${platform}_${arch}_${abi}.node`);

let addon;
try {
  addon = require(file);
} catch (err) {
  throw new Error(`[dframework-binaries] failed to load native addon at ${file}: ${err.message}. Run "node src/install.mjs" or "npm run build" to install or compile it.`);
}

export const version = addon.version;

export default addon;