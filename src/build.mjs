/*
 * copyright 2019-2026 dstrn
 * licensed under the apache license, version 2.0
 * https://www.apache.org/licenses/LICENSE-2.0
 */

import { execSync, spawnSync } from 'child_process';
import fs from 'fs';
import path from 'path';
import { fileURLToPath } from 'url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '..');
const uwsSrc = path.join(__dirname, 'uws_src');
const arch = process.arch;
const platform = process.platform;
const abi = process.versions.modules;
const supportedPlatforms = ['darwin', 'linux', 'win32'];
const supportedArch = ['arm64', 'x64'];
const isSupportedTarget = supportedPlatforms.includes(platform) && supportedArch.includes(arch) && (platform !== 'win32' || arch === 'x64');
if (!isSupportedTarget) {
  console.error(`[binaries] unsupported platform ${platform}-${arch} for native transport`);
  console.error('  supported: darwin arm64/x64, linux arm64/x64 (glibc), win32 x64 only');
  console.error('  musl targets (for example alpine) must build from source on the target machine');
  process.exit(1);
}
const outFile = path.join(repoRoot, 'dist', `dfws_${platform}_${arch}_${abi}.node`);
const pkgVersion = JSON.parse(fs.readFileSync(path.join(repoRoot, 'package.json'), 'utf8')).version;
fs.writeFileSync(path.join(repoRoot, 'dfws_version.h'), `#pragma once\n#define DFWS_VERSION "${pkgVersion}"\n`);
const localNodeInc = path.join(repoRoot, '.node_headers');
let nodeInc = localNodeInc;

async function downloadFile(sourceUrl, destPath) {
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), 120000);
  try {
    const res = await fetch(sourceUrl, { signal: controller.signal });
    if (!res.ok) throw new Error(`failed to download ${sourceUrl}: status ${res.status}`);
    const buf = Buffer.from(await res.arrayBuffer());
    fs.writeFileSync(destPath, buf);
  } finally {
    clearTimeout(timer);
  }
}

function resolveStagedInclude(stagingDir, nodeVersion) {
  const stagedInclude = path.join(stagingDir, `node-v${nodeVersion}`, 'include');
  if (fs.existsSync(stagedInclude)) {
    const subdir = path.join(stagedInclude, 'node');
    return fs.existsSync(subdir) ? subdir : stagedInclude;
  }
  const alt = path.join(stagingDir, 'include');
  if (fs.existsSync(alt)) return alt;
  return null;
}

function cachedHeaderAbi() {
  const versionHeader = path.join(localNodeInc, 'node_version.h');
  if (!fs.existsSync(versionHeader)) return null;
  const match = fs.readFileSync(versionHeader, 'utf8').match(/#define NODE_MODULE_VERSION (\d+)/);
  return match ? match[1] : null;
}

async function ensureNodeHeaders() {
  if (fs.existsSync(path.join(localNodeInc, 'node.h')) && fs.existsSync(path.join(localNodeInc, 'uv.h'))) {
    if (cachedHeaderAbi() === String(abi)) {
      return;
    }
    console.log(`  cached node headers target abi ${cachedHeaderAbi()}, expected ${abi}, refreshing`);
    fs.rmSync(localNodeInc, { recursive: true, force: true });
  }

  if (process.env.DFW_SKIP_HEADER_DOWNLOAD === '1') {
    throw new Error(`node headers missing in ${localNodeInc} and DFW_SKIP_HEADER_DOWNLOAD is set`);
  }

  const nodeVersion = process.versions.node;
  const finalIncludeDir = localNodeInc;
  nodeInc = localNodeInc;

  console.log(`  downloading node-v${nodeVersion} headers, target ${finalIncludeDir}`);
  const url = `https://nodejs.org/dist/v${nodeVersion}/node-v${nodeVersion}-headers.tar.gz`;
  const tarball = path.join(repoRoot, '.node_headers.tar.gz');
  const stagingDir = path.join(repoRoot, '.node_headers_stage');

  const v8FastHeader = path.join(finalIncludeDir, 'v8-fast-api-calls.h');

  if (fs.existsSync(stagingDir)) {
    fs.rmSync(stagingDir, { recursive: true, force: true });
  }
  fs.mkdirSync(stagingDir, { recursive: true });

  try {
    await downloadFile(url, tarball);
    if (platform === 'win32') {
      execSync(`tar -xzf "${tarball.replace(/\\/g, '/')}" -C "${stagingDir.replace(/\\/g, '/')}"`,
        { stdio: 'inherit', shell: 'cmd.exe' });
    } else {
      execSync(`tar -xzf "${tarball}" -C "${stagingDir}"`, { stdio: 'inherit' });
    }
    const sourceInclude = resolveStagedInclude(stagingDir, nodeVersion);
    if (!sourceInclude) {
      throw new Error(`cannot find include dir in ${stagingDir} after tar extract`);
    }

    fs.mkdirSync(finalIncludeDir, { recursive: true });
    copyRecursiveSync(sourceInclude, finalIncludeDir);

    if (!fs.existsSync(v8FastHeader)) {
      const fastUrl = `https://raw.githubusercontent.com/nodejs/node/v${nodeVersion}/deps/v8/include/v8-fast-api-calls.h`;
      console.log(`  downloading missing ${path.basename(v8FastHeader)} from nodejs/node@${nodeVersion}`);
      await downloadFile(fastUrl, v8FastHeader);
    }

    const uvH = path.join(finalIncludeDir, 'uv.h');
    if (!fs.existsSync(uvH)) {
      throw new Error(`uv.h missing at ${uvH} after copy (staged: ${fs.readdirSync(stagingDir).join(',')})`);
    }
    fs.rmSync(stagingDir, { recursive: true, force: true });
    fs.unlinkSync(tarball);
  } catch (err) {
    console.error('  failed to download headers:', err.message);
    process.exit(1);
  }
}

function copyRecursiveSync(src, dst) {
  if (!fs.existsSync(dst)) fs.mkdirSync(dst, { recursive: true });
  for (const entry of fs.readdirSync(src, { withFileTypes: true })) {
    const spath = path.join(src, entry.name);
    const dpath = path.join(dst, entry.name);
    if (entry.isDirectory()) {
      copyRecursiveSync(spath, dpath);
    } else if (entry.isSymbolicLink()) {
      const real = fs.readlinkSync(spath);
      fs.rmSync(dpath, { force: true });
      fs.symlinkSync(real, dpath);
    } else { fs.copyFileSync(spath, dpath); }
  }
}
await ensureNodeHeaders();

console.log('building dfw transport addon...');
console.log(`  platform: ${platform} ${arch}`);
console.log(`  node abi: ${abi}`);
console.log(`  node includes: ${nodeInc}`);
console.log(`  uws source: ${uwsSrc}`);
console.log(`  output: ${outFile}`);

function hasCommand(cmd) {
  const binary = platform === 'win32' ? 'where' : 'which';
  const r = spawnSync(binary, [cmd], { stdio: 'ignore' });
  return r.status === 0;
}

let cc;
let cxx;
let systemCFlags = [];
let systemLFlags = [];
let perObjFile = (name) => path.join(objDir, name + '.o');
let vcvarsCmd = null;

const openssl = findOpenSSLPaths();

function inspectDarwinOpenSSLPath(p) {
  const inc = path.join(p, 'include');
  if (!fs.existsSync(path.join(inc, 'openssl', 'ssl.h'))) return null;
  const libDir = path.join(p, 'lib');
  const staticSsl = path.join(libDir, 'libssl.a');
  const staticCrypto = path.join(libDir, 'libcrypto.a');
  const hasStatic = fs.existsSync(staticSsl) && fs.existsSync(staticCrypto);
  const flags = hasStatic ? [staticSsl, staticCrypto] : [`-L${libDir}`, '-lssl', '-lcrypto'];
  return { include: inc, lib: libDir, flags };
}

function getBrewPrefix(name) {
  const r = spawnSync('brew', ['--prefix', name], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] });
  if (r.status !== 0 || !r.stdout) return '';
  return r.stdout.trim();
}

function findDarwinOpenSSL() {
  const defaultPaths = [
    '/opt/homebrew/opt/openssl@3',
    '/opt/homebrew/opt/openssl',
    '/usr/local/opt/openssl@3',
    '/usr/local/opt/openssl'
  ];
  for (const p of defaultPaths) {
    const res = inspectDarwinOpenSSLPath(p);
    if (res) return res;
  }

  const brewNames = ['openssl@3', 'openssl@1.1', 'openssl'];
  for (const name of brewNames) {
    const prefix = getBrewPrefix(name);
    if (!prefix) continue;
    const res = inspectDarwinOpenSSLPath(prefix);
    if (res) return res;
  }
  return null;
}

function probePkgConfigOpenSSL() {
  const rCflags = spawnSync('pkg-config', ['--cflags', 'openssl'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] });
  if (rCflags.status !== 0) return null;
  const rLibs = spawnSync('pkg-config', ['--static', '--libs', 'openssl'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] });
  if (rLibs.status !== 0 || !rLibs.stdout) return null;

  const incMatch = rCflags.stdout.match(/-I(\S+)/);
  return {
    include: incMatch ? incMatch[1] : '',
    lib: '',
    flags: rLibs.stdout.trim().split(/\s+/).filter(Boolean)
  };
}

function findLinuxOpenSSL() {
  const pkgConfig = probePkgConfigOpenSSL();
  if (pkgConfig) return pkgConfig;

  const staticCandidates = [
    ['/usr/lib/x86_64-linux-gnu/libssl.a', '/usr/lib/x86_64-linux-gnu/libcrypto.a'],
    ['/usr/lib/aarch64-linux-gnu/libssl.a', '/usr/lib/aarch64-linux-gnu/libcrypto.a'],
    ['/usr/lib64/libssl.a', '/usr/lib64/libcrypto.a'],
    ['/usr/lib/libssl.a', '/usr/lib/libcrypto.a']
  ];

  for (const [sslA, cryptoA] of staticCandidates) {
    if (fs.existsSync(sslA) && fs.existsSync(cryptoA)) {
      return {
        include: fs.existsSync('/usr/include/openssl/ssl.h') ? '/usr/include' : '',
        lib: path.dirname(sslA),
        flags: [sslA, cryptoA, '-ldl', '-lz']
      };
    }
  }

  return { include: '', lib: '', flags: ['-lssl', '-lcrypto'] };
}

function inspectWindowsOpenSSLPath(p) {
  const inc = path.join(p, 'include');
  if (!fs.existsSync(path.join(inc, 'openssl', 'ssl.h'))) return null;

  const libCandidates = [
    path.join(p, 'lib', 'VC', 'x64', 'MD'),
    path.join(p, 'lib', 'VC'),
    path.join(p, 'lib')
  ];

  for (const ld of libCandidates) {
    if (!fs.existsSync(ld)) continue;
    const isStatic = fs.existsSync(path.join(ld, 'libssl_static.lib'));
    const sslLib = isStatic ? 'libssl_static.lib' : 'libssl.lib';
    const cryptoLib = isStatic ? 'libcrypto_static.lib' : 'libcrypto.lib';
    return {
      include: inc,
      lib: ld,
      libs: [sslLib, cryptoLib, 'Crypt32.lib', 'user32.lib'],
      flags: [`/LIBPATH:"${ld}"`, sslLib, cryptoLib]
    };
  }

  return {
    include: inc,
    lib: '',
    libs: ['libssl.lib', 'libcrypto.lib', 'Crypt32.lib', 'user32.lib'],
    flags: ['libssl.lib', 'libcrypto.lib']
  };
}

function findWindowsOpenSSL() {
  const envPaths = [
    process.env.OPENSSL_ROOT_DIR,
    process.env.OPENSSL_DIR,
    process.env.OPENSSL_PATH
  ].filter(Boolean);

  const candidates = [
    ...envPaths,
    'C:\\Program Files\\OpenSSL-Win64',
    'C:\\Program Files\\OpenSSL',
    'C:\\Program Files (x86)\\OpenSSL-Win32',
    'C:\\Program Files (x86)\\OpenSSL',
    'C:\\OpenSSL-Win64',
    'C:\\OpenSSL',
    'C:\\vcpkg\\installed\\x64-windows'
  ];

  for (const p of candidates) {
    const res = inspectWindowsOpenSSLPath(p);
    if (res) return res;
  }

  return {
    include: '',
    lib: '',
    libs: ['libssl.lib', 'libcrypto.lib', 'Crypt32.lib', 'user32.lib'],
    flags: ['libssl.lib', 'libcrypto.lib']
  };
}

function findOpenSSLPaths() {
  if (platform === 'win32') return findWindowsOpenSSL();
  if (platform === 'darwin') {
    const darwin = findDarwinOpenSSL();
    if (darwin) return darwin;
  }
  return findLinuxOpenSSL();
}

if (platform === 'darwin') {
  cc = 'clang';
  cxx = 'clang++';
  systemLFlags = ['-undefined', 'dynamic_lookup', ...openssl.flags];
} else if (platform === 'linux') {
  if (hasCommand('clang++')) {
    cc = 'clang';
    cxx = 'clang++';
  } else if (hasCommand('g++')) {
    cc = 'gcc';
    cxx = 'g++';
  } else {
    console.error('  error: no C/C++ compiler found (need clang or gcc on linux). install build-essential or clang.');
    process.exit(1);
  }
  systemLFlags = ['-fPIC', '-pthread', ...openssl.flags];
  systemCFlags = ['-D_GNU_SOURCE'];
}

if (platform === 'win32') {

  const preferClang = process.env.DFW_USE_CLANG_CL === '1';
  if (preferClang) {
    cc = 'clang-cl';
    cxx = 'clang-cl';
  } else {
    cc = 'cl';
    cxx = 'cl';
  }
  systemCFlags = ['/DWIN32', '/D_WINDOWS', '/D_CRT_SECURE_NO_WARNINGS', '/DOPENSSL_NO_ASM', '/DWIN32_LEAN_AND_MEAN'];
  systemLFlags = [
    `/LIBPATH:"${nodeInc}"`,
    ...(openssl.lib ? [`/LIBPATH:"${openssl.lib}"`] : []),
    '/DEFAULTLIB:Ws2_32.lib',
    '/DEFAULTLIB:IPHLPAPI.lib',
    '/DEFAULTLIB:Crypt32.lib',
    '/DEFAULTLIB:user32.lib',
    ...(openssl.libs || ['libssl.lib', 'libcrypto.lib']).map((l) => `/DEFAULTLIB:${l}`),
  ];
  perObjFile = (name) => path.join(objDir, name + '.obj');
  const envReady = !!(process.env.INCLUDE && process.env.LIB);
  if (!envReady && cxx === 'cl') {
    vcvarsCmd = findVcvars64();
    if (!vcvarsCmd) {
      console.error('  error: could not find Visual Studio 2022 Build Tools (vcvars64.bat)');
      process.exit(1);
    }
  } else { vcvarsCmd = null; }
}

function findVcvars64() {
  const candidates = [
    'C:\\Program Files\\Microsoft Visual Studio\\18\\Enterprise\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\18\\BuildTools\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\18\\Professional\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\2022\\Enterprise\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\2022\\BuildTools\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\VC\\Auxiliary\\Build\\vcvars64.bat',
    'C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\VC\\Auxiliary\\Build\\vcvars64.bat',
  ];
  for (const p of candidates) {
    if (fs.existsSync(p)) return p;
  }
  const vswhere = 'C:\\Program Files (x86)\\Microsoft Visual Studio\\Installer\\vswhere.exe';
  if (!fs.existsSync(vswhere)) return null;

  const r = spawnSync(vswhere, [
    '-latest',
    '-products', '*',
    '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
    '-property', 'installationPath'
  ], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] });

  if (r.status === 0 && r.stdout) {
    const installPath = r.stdout.trim();
    if (installPath) return path.join(installPath, 'VC\\Auxiliary\\Build\\vcvars64.bat');
  }
  return null;
}

const commonFlags = [
  '-DLIBUS_USE_LIBUV',
  '-DLIBUS_USE_OPENSSL',
  '-DUWS_HTTPRESPONSE_NO_WRITEMARK',
  '-O3',
  '-flto',
  '-c',
  '-fvisibility=hidden',
  '-fvisibility-inlines-hidden',
  '-ffunction-sections',
  '-fdata-sections',
  '-fPIC',
  ...systemCFlags,
  ...(openssl.include ? ['-I', openssl.include] : []),
  '-I', path.join(uwsSrc, 'uWebSockets/uSockets/src'),
  '-I', path.join(uwsSrc, 'uWebSockets/src'),
  '-I', path.join(uwsSrc, 'uws_js'),
  '-I', __dirname,
  '-I', nodeInc,
];

const cFlags = commonFlags;
const cppFlags = [...commonFlags, '-std=c++20', '-fno-exceptions', '-fno-rtti'];

const cFiles = [
  'uWebSockets/uSockets/src/bsd.c',
  'uWebSockets/uSockets/src/context.c',
  'uWebSockets/uSockets/src/loop.c',
  'uWebSockets/uSockets/src/socket.c',
  'uWebSockets/uSockets/src/eventing/libuv.c',
  'uWebSockets/uSockets/src/crypto/openssl.c',
].map(f => path.join(uwsSrc, f));

const cppFiles = [
  path.join(repoRoot, 'addon.cpp'),
  path.join(uwsSrc, 'uWebSockets/uSockets/src/crypto/sni_tree.cpp'),
];

const objDir = path.join(repoRoot, '.obj');
if (!fs.existsSync(objDir)) fs.mkdirSync(objDir, { recursive: true });

const objFiles = [];

function quotePath(p) {
  if (platform === 'win32') return `'${p.replace(/'/g, "''")}'`;
  return `"${p}"`;
}

function buildAtOnceCompilerFlags(isCpp) {
  if (platform === 'win32') {
    const stdFlag = isCpp ? '/std:c++20' : '/std:c11';

    const slash = (p) => p.replace(/\\/g, '/');
    return [
      '/nologo', '/c', '/EHsc', '/O2', stdFlag, '/Zc:__cplusplus',
      '/MD',

      '/DLIBUS_USE_OPENSSL', '/DUWS_HTTPRESPONSE_NO_WRITEMARK',
      '/DLIBUS_USE_LIBUV',
      `/I"${slash(nodeInc)}"`,
      `/I"${slash(path.join(uwsSrc, 'uWebSockets/src'))}"`,
      `/I"${slash(path.join(uwsSrc, 'uWebSockets/uSockets/src'))}"`,
      `/I"${slash(path.join(uwsSrc, 'uws_js'))}"`,
      `/I"${slash(repoRoot)}"`,
      ...(openssl.include ? [`/I"${slash(openssl.include)}"`] : []),
      ...systemCFlags,
    ];
  }
  return commonFlags;
}

function perFileCmd(file, objFile, isCpp) {
  if (platform === 'win32') {
    const flags = buildAtOnceCompilerFlags(isCpp);

    const slash = (p) => p.replace(/\\/g, '/');
    const langFlag = isCpp ? '/Tp' : '/Tc';
    flags.push(langFlag, `"${slash(file)}"`, `/Fo:"${slash(objFile)}"`);
    const bat = path.join(objDir, `compile_${path.basename(file, path.extname(file))}.bat`);
    fs.writeFileSync(bat, `@echo off\r\n${cc} ${flags.join(' ')} \r\n`);

    console.log(`    ${bat}`);
    console.log(`      ${fs.readFileSync(bat, 'utf-8').replace(/\r?\n/g, ' ')}`);
    return { exe: bat };
  }

  const flags = (isCpp ? cppFlags : cFlags).join(' ');
  const langFlag = isCpp ? '-x c++' : '-x c';
  return {
    exe: isCpp ? cxx : cc,
    args: [langFlag, flags, quotePath(file), '-o', quotePath(objFile)],
  };
}

function ensureWindowsNodeLib(nodeLibPath, nodeLibUrl, slash) {
  if (fs.existsSync(nodeLibPath)) return;
  console.log(`  downloading ${path.basename(nodeLibPath)}`);
  if (process.env.DFW_SKIP_HEADER_DOWNLOAD === '1') {
    console.error('  cannot skip: node.lib required for link');
    process.exit(1);
  }

  const useCurl = hasCommand('curl');
  const r = useCurl
    ? spawnSync('curl', ['-fsSL', '--max-time', '120', nodeLibUrl, '-o', nodeLibPath], { stdio: 'inherit' })
    : spawnSync('powershell', ['-NoProfile', '-Command', `Invoke-WebRequest -Uri '${nodeLibUrl}' -OutFile '${slash(nodeLibPath)}'`], { stdio: 'inherit' });

  if (r.status !== 0 || !fs.existsSync(nodeLibPath)) {
    console.error('  failed to download node.lib');
    process.exit(1);
  }
}

function buildWindowsClangLinkArgs(objs, out, ctx) {
  const { slashInc, nodeLibPath, slash } = ctx;
  return [
    '/nologo',
    '/LD',
    '/MD',
    `/Fe:"${slash(out)}"`,
    ...objs.map(o => `"${slash(o)}"`),
    '/link',
    `/LIBPATH:"${slashInc}"`,
    ...(openssl.lib ? [`/LIBPATH:"${slash(openssl.lib)}"`] : []),
    '/SUBSYSTEM:CONSOLE',
    '/NOENTRY',
    `/DEFAULTLIB:"${slash(nodeLibPath)}"`,
    '/DEFAULTLIB:ucrt.lib',
    '/DEFAULTLIB:vcruntime.lib',
    '/DEFAULTLIB:msvcrt.lib',
    '/DEFAULTLIB:msvcprt.lib',
    '/DEFAULTLIB:Ws2_32.lib',
    '/DEFAULTLIB:IPHLPAPI.lib',
    '/DEFAULTLIB:kernel32.lib',
    '/DEFAULTLIB:advapi32.lib',
    '/DEFAULTLIB:Crypt32.lib',
    '/DEFAULTLIB:user32.lib',
    ...(openssl.libs || ['libssl.lib', 'libcrypto.lib']).map((l) => `/DEFAULTLIB:${l}`),
    `/EXPORT:node_register_module_v${abi}`
  ];
}

function buildWindowsMsvcLinkArgs(objs, out, ctx) {
  const { slashInc, nodeLibPath, machine, slash } = ctx;
  return [
    '/nologo', '/DLL', `/MACHINE:${machine}`, `/OUT:"${slash(out)}"`,
    `/LIBPATH:"${slashInc}"`,
    ...(openssl.lib ? [`/LIBPATH:"${slash(openssl.lib)}"`] : []),
    '/SUBSYSTEM:CONSOLE',
    '/DEFAULTLIB:msvcrt.lib', '/DEFAULTLIB:msvcprt.lib', '/DEFAULTLIB:ucrt.lib', '/DEFAULTLIB:vcruntime.lib', '/DEFAULTLIB:Ws2_32.lib',
    '/DEFAULTLIB:IPHLPAPI.lib',
    '/DEFAULTLIB:kernel32.lib',
    '/DEFAULTLIB:advapi32.lib',
    '/DEFAULTLIB:Crypt32.lib',
    '/DEFAULTLIB:user32.lib',
    ...(openssl.libs || ['libssl.lib', 'libcrypto.lib']).map((l) => `/DEFAULTLIB:${l}`),
    `/EXPORT:node_register_module_v${abi}`,
    `/DEFAULTLIB:"${slash(nodeLibPath)}"`,
    ...objs.map(o => `"${slash(o)}"`)
  ];
}

function linkWindowsCmd(objs, out) {
  const machine = arch === 'arm64' ? 'ARM64' : 'X64';
  const slash = (p) => p.replace(/\\/g, '/');
  const slashInc = slash(nodeInc);
  const archBit = arch === 'arm64' ? 'win-arm64' : 'win-x64';
  const nodeLibUrl = `https://nodejs.org/dist/v${process.versions.node}/${archBit}/node.lib`;
  const nodeLibPath = path.join(repoRoot, `.node-${archBit}.lib`);

  ensureWindowsNodeLib(nodeLibPath, nodeLibUrl, slash);

  const useClang = cc === 'clang-cl';
  const ctx = { slashInc, nodeLibPath, machine, slash };
  const linkArgs = useClang
    ? buildWindowsClangLinkArgs(objs, out, ctx)
    : buildWindowsMsvcLinkArgs(objs, out, ctx);

  let compilerBinary = 'link';
  if (useClang) {
    compilerBinary = cc;
  } else if (cc !== 'cl') {
    compilerBinary = 'lld-link';
  }
  const bat = path.join(objDir, 'link.bat');
  fs.writeFileSync(bat, `@echo off\r\n${compilerBinary} ${linkArgs.join(' ')} \r\n`);
  console.log(`    ${bat}`);
  console.log(`      ${fs.readFileSync(bat, 'utf-8').replace(/\r?\n/g, ' ')}`);
  return { exe: bat };
}

function linkCmd(objs, out) {
  if (platform === 'win32') return linkWindowsCmd(objs, out);
  const flags = ['-shared', '-flto', '-O3', ...systemLFlags].join(' ');
  return { exe: cxx, args: [`${flags} ${objs.map(o => quotePath(o)).join(' ')} -o ${quotePath(out)}`] };
}

function runCmd(cmd) {
  if (platform === 'win32') {
    const isBat = cmd.endsWith('.bat') && fs.existsSync(cmd);
    if (!isBat) {
      return spawnSync('cmd.exe', ['/d', '/s', '/c', cmd], { stdio: 'inherit' });
    }
    let batToRun = cmd;
    if (vcvarsCmd) {
      batToRun = path.join(objDir, 'run_wrapper.bat');
      fs.writeFileSync(batToRun, `@call "${vcvarsCmd}" >nul\r\ncall "${cmd.replace(/\//g, '\\')}" \r\n`);
    }
    return spawnSync('cmd.exe', ['/d', '/s', '/c', batToRun], { stdio: 'inherit' });
  }
  return spawnSync('sh', ['-c', cmd], { stdio: 'inherit' });
}

for (const f of cFiles) {
  const obj = perObjFile(path.basename(f, '.c'));
  const cmd = perFileCmd(f, obj, false);
  const cmdStr = (platform === 'win32') ? cmd.exe : `${cmd.exe} ${cmd.args.join(' ')}`;
  console.log(`  cc ${path.basename(f)}`);
  const r = runCmd(cmdStr);
  if (r.status !== 0) {
    console.error(`compile failed for ${f}`);
    process.exit(r.status || 1);
  }
  objFiles.push(obj);
}

for (const f of cppFiles) {
  const obj = perObjFile(path.basename(f, '.cpp'));
  const cmd = perFileCmd(f, obj, true);
  const cmdStr = (platform === 'win32') ? cmd.exe : `${cmd.exe} ${cmd.args.join(' ')}`;
  console.log(`  c++ ${path.basename(f)}`);
  const r = runCmd(cmdStr);
  if (r.status !== 0) {
    console.error(`compile failed for ${f}`);
    process.exit(r.status || 1);
  }
  objFiles.push(obj);
}

const outsDir = path.dirname(outFile);
if (!fs.existsSync(outsDir)) fs.mkdirSync(outsDir, { recursive: true });

const final = linkCmd(objFiles, outFile);
const finalStr = (platform === 'win32') ? final.exe : `${final.exe} ${final.args.join(' ')}`;
console.log(`  linking ${path.basename(outFile)}`);
const lr = runCmd(finalStr);
if (lr.status !== 0) {
  console.error(`link failed`);
  process.exit(lr.status || 1);
}

if (platform === 'darwin') {
  const signing = runCmd(`codesign -s - -f "${outFile}"`);
  if (signing.status !== 0) {
    console.error(`codesign failed with exit code ${signing.status}`);
    process.exit(signing.status || 1);
  }
}

const loadCheckScript = 'const m = require(' + JSON.stringify(outFile) + ');'
  + ' const app = m.App || (m.default && m.default.App);'
  + ' const sslApp = m.SSLApp || (m.default && m.default.SSLApp);'
  + ' if (typeof app !== "function" || typeof sslApp !== "function") { console.error("addon does not export expected App and SSLApp constructors"); process.exit(1); }';
const loadCheck = spawnSync(process.execPath, ['-e', loadCheckScript], { stdio: 'inherit' });
if (loadCheck.status !== 0) {
  console.error(`load check failed for ${outFile} with exit code ${loadCheck.status}`);
  process.exit(loadCheck.status || 1);
}
console.log('load check passed');

console.log(`built: ${outFile}`);