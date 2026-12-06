// SPDX-License-Identifier: MIT
import fs from 'node:fs/promises';
import path from 'node:path';
import http2 from 'node:http2';
import {execFileSync, spawn, spawnSync} from 'node:child_process';
const [buildArg, engine = 'wine'] = process.argv.slice(2);
if (!buildArg || process.argv.length > 4)
  throw Error('Usage: test-http-reuse.mjs BUILD_DIRECTORY [WINE_EXECUTABLE]');
const build = await fs.realpath(buildArg);
const root = await fs.mkdtemp(path.join(build, 'http-reuse-fixture-'));
await fs.chmod(root, 0o700);
const prefix = path.join(root, 'pfx');
const env = {...process.env, WINEPREFIX: prefix, WINEARCH: 'win64', WINEDEBUG: '-all',
  WINEDLLOVERRIDES: 'mscoree,mshtml,winemenubuilder.exe=d'};
for (const key of Object.keys(env))
  if (/^(XODUS_|XUSER_|NEXUS_|XGAMERUNTIME_|STEAM_COMPAT_|SteamAppId$|SteamGameId$|WINEDLLPATH$)/.test(key)) delete env[key];
env.NEXUS_HTTP_REUSE_TEST_PREFIX = prefix;
const key = path.join(root, 'server.key'), cert = path.join(root, 'server.pem'), der = path.join(root, 'server.der');
execFileSync('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1', '-keyout', key,
  '-out', cert, '-subj', '/CN=localhost', '-addext', 'subjectAltName=DNS:localhost', '-addext', 'extendedKeyUsage=serverAuth'], {stdio: 'ignore'});
execFileSync('openssl', ['x509', '-in', cert, '-outform', 'DER', '-out', der]);
await fs.chmod(key, 0o600);
const server = http2.createSecureServer({key: await fs.readFile(key), cert: await fs.readFile(cert), allowHTTP1: true});
let connections = 0, requests = 0;
const sockets = new Set();
const batches = [new Set(), new Set()];
server.on('connection', socket => { sockets.add(socket); socket.on('close', () => sockets.delete(socket)); });
server.on('secureConnection', () => ++connections);
server.on('request', (request, response) => {
  const index = requests++;
  const batch = batches[Math.floor(index / 4)];
  batch?.add(request.socket);
  const chunks = [];
  request.on('data', chunk => chunks.push(chunk));
  request.on('end', () => {
    const expectedMethod = index % 4 === 3 ? 'DELETE' : 'PUT';
    const expectedSize = index % 4 === 1 ? 26 : index % 4 === 2 ? 2901 : 0;
    const valid = batch && request.httpVersion === '1.1' &&
      request.url === '/round/' + index && request.method === expectedMethod &&
      Buffer.concat(chunks).equals(Buffer.alloc(expectedSize, 97 + index));
    const body = index % 4 === 3 ? Buffer.alloc(0) : Buffer.from('response-' + index);
    response.writeHead(valid ? 200 : 400, {'content-length': body.length});
    response.end(body);
  });
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const run = (args, timeout = 60000) => new Promise((resolve, reject) => {
  const child = spawn(engine, args, {env, stdio: ['ignore', 'pipe', 'pipe']});
  let output = '';
  child.stdout.on('data', bytes => output += bytes);
  child.stderr.on('data', bytes => output += bytes);
  const timer = setTimeout(() => {
    child.kill('SIGKILL');
    child.stdout.destroy(); child.stderr.destroy();
    resolve({code: null, timedOut: true, output});
  }, timeout);
  child.on('error', error => { clearTimeout(timer); reject(error); });
  child.on('close', code => { clearTimeout(timer); resolve({code, output}); });
});
let result;
try {
  const boot = await run(['wineboot.exe', '--init']);
  if (boot.code !== 0) throw Error('Synthetic wineboot failed: ' + boot.output);
  result = await run([path.join(build, 'bin/nexus_http-reuse.exe'), String(server.address().port), der]);
  await fs.writeFile(path.join(root, 'client.log'), result.output, {mode: 0o600});
  const passed = result.code === 0 && /CHECKS 8 FAILURES 0/.test(result.output) &&
    requests === 8 && connections <= batches.length && batches.every(batch => batch.size === 1);
  const evidence = {passed, requests, connections, exitCode: result.code};
  await fs.writeFile(path.join(root, 'results.json'), JSON.stringify(evidence, null, 2) + '\n', {mode: 0o600});
  console.log(JSON.stringify(evidence));
  if (!passed) throw Error('Sequential raw requests did not reuse their TLS connection; see client.log');
} finally {
  for (const socket of sockets) socket.destroy();
  server.close();
  const wineserver = env.WINESERVER || 'wineserver';
  const stop = spawnSync(wineserver, ['-k'], {env, stdio: 'ignore', timeout: 10000});
  if (stop.error || stop.signal || ![0, 1].includes(stop.status)) throw Error('Synthetic wineserver cleanup failed');
  execFileSync(wineserver, ['-w'], {env, stdio: 'ignore', timeout: 10000});
}
