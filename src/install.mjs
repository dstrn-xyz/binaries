/*
 * copyright 2019-2026 dstrn
 * licensed under the apache license, version 2.0
 * https://www.apache.org/licenses/LICENSE-2.0
 */

import { spawnSync } from 'child_process';
import fs from 'fs';
import path from 'path';
import { fileURLToPath } from 'url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '..');

const platform = process.platform;
const arch = process.arch;
const abi = process.versions.modules;
const targetFile = path.join(repoRoot, 'dist', `dfws_${platform}_${arch}_${abi}.node`);

const supportedPlatforms = ['darwin', 'linux', 'win32'];
const supportedArch = ['arm64', 'x64'];
const isSupportedTarget = supportedPlatforms.includes(platform) && supportedArch.includes(arch) && (platform !== 'win32' || arch === 'x64');
if (!isSupportedTarget) {
  console.error(`[binaries] unsupported platform ${platform}-${arch} for native transport`);
  console.error('  supported: darwin arm64/x64, linux arm64/x64 (glibc), win32 x64 only');
  console.error('  musl targets (for example alpine) must build from source on the target machine');
  process.exit(1);
}

if (!fs.existsSync(path.dirname(targetFile))) {
  fs.mkdirSync(path.dirname(targetFile), { recursive: true });
}

if (fs.existsSync(targetFile) && fs.statSync(targetFile).size > 10000) { process.exit(0); }

console.log(`[binaries] no prebuilt addon for ${platform}-${arch}-abi${abi}, building from source`);

const r = spawnSync(process.execPath, [path.join(__dirname, 'build.mjs')], {
  stdio: 'inherit',
  env: process.env,
});

if (r.status !== 0) {
  console.error(`[binaries] build failed with exit code ${r.status}`);
  console.error('  install a C++ toolchain to build the native addon:');
  console.error('    macos: install command line tools xcode-select --install');
  console.error('    ubuntu/debian: apt install build-essential python3');
  console.error('    fedora/rhel: dnf install gcc-c++ make python3');
  console.error('    alpine: apk add g++ make python3');
  process.exit(r.status || 1);
}

if (fs.existsSync(targetFile) && fs.statSync(targetFile).size > 10000) {
  console.log(`[binaries] built ${path.basename(targetFile)}`);
} else {
  console.error(`[binaries] build reported success but no output at ${targetFile}`);
  process.exit(1);
}