import assert from 'node:assert/strict';
import { execSync } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import https from 'node:https';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import tls from 'node:tls';
import { describe, it } from 'node:test';
import dfws from '../index.js';

const listenEphemeral = (app) => new Promise((resolve, reject) => {
  app.listen(0, (token) => {
    if (!token) return reject(new Error('listen failed'));
    const port = dfws.us_socket_local_port(token);
    if (port <= 0) return reject(new Error('invalid local port'));
    resolve({ token, port });
  });
});

const rawExchange = (port, payload, settleText) => new Promise((resolve) => {
  const sock = net.connect(port, '127.0.0.1', () => {
    sock.write(payload);
  });
  let data = '';
  let settled = false;
  const finish = () => {
    if (settled) return;
    settled = true;
    sock.destroy();
    resolve(data);
  };
  sock.on('data', (chunk) => {
    data += chunk;
    if (settleText && data.includes(settleText)) finish();
  });
  sock.on('end', finish);
  sock.on('error', finish);
  sock.setTimeout(4000, finish);
});

describe('native transport addon', () => {
  it('exports addon symbols', () => {
    assert.equal(typeof dfws.App, 'function');
    assert.equal(typeof dfws.SSLApp, 'function');
    assert.equal(typeof dfws.us_listen_socket_close, 'function');
    assert.equal(typeof dfws.us_socket_local_port, 'function');
    assert.equal(typeof dfws.DISABLED, 'number');
    assert.equal(dfws.version, '0.21.0');
  });

  it('constructs app instance with transport methods', () => {
    const app = dfws.App();
    assert.equal(typeof app.any, 'function');
    assert.equal(typeof app.ws, 'function');
    assert.equal(typeof app.listen, 'function');
    assert.equal(typeof app.close, 'function');
    assert.equal(typeof app.closeAsync, 'function');
    app.close();
  });

  it('closeAsync executes callback on next tick', async () => {
    const app = dfws.App();
    await new Promise((resolve) => {
      app.closeAsync(() => resolve());
    });
  });

  it('fires closeAsync callback when the app is already closed', async () => {
    const app = dfws.App();
    app.close();
    await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('closeAsync callback did not fire')), 2000);
      app.closeAsync(() => {
        clearTimeout(timer);
        resolve();
      });
    });
  });

  it('serves http requests on bound socket with rfc 7231 date header', async () => {
    const app = dfws.App();

    app.any('/*', (res, req) => {
      const url = req.getUrl();
      res.cork(() => {
        res.writeStatus('200 OK').writeHeader('Content-Type', 'text/plain');
        res.end(url);
      });
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/test-route`);
      const body = await response.text();
      assert.equal(response.status, 200);
      assert.equal(body, '/test-route');

      const dateHeader = response.headers.get('date');
      assert.ok(dateHeader, 'date header must be present');
      const datePattern = /^[A-Z][a-z]{2}, \d{2} [A-Z][a-z]{2} \d{4} \d{2}:\d{2}:\d{2} GMT$/;
      assert.match(dateHeader, datePattern);
    } finally {
      app.close();
    }
  });

  it('sends a composed header block verbatim in one response', async () => {
    const app = dfws.App();

    const block = [
      'Content-Type: application/json',
      'X-Custom: one',
      'Set-Cookie: a=1; Path=/',
      'Set-Cookie: b=2; Path=/',
      'X-Request-Id: req-composed-42'
    ].join('\r\n');

    app.any('/*', (res, req) => {
      const url = req.getUrl();
      if (url === '/composed-trailing') {
        res.send('201 Created', block + '\r\n', '{"ok":true}', false);
      } else {
        res.send('200 OK', block, '{"ok":true}', false);
      }
    });

    const { port } = await listenEphemeral(app);

    const getRaw = (requestPath) => new Promise((resolve, reject) => {
      const req = http.get({ host: '127.0.0.1', port, path: requestPath }, (res) => {
        let data = '';
        res.setEncoding('utf8');
        res.on('data', (chunk) => { data += chunk; });
        res.on('end', () => resolve({ statusCode: res.statusCode, statusMessage: res.statusMessage, rawHeaders: res.rawHeaders, body: data }));
      });
      req.on('error', reject);
    });

    const pairsOf = (rawHeaders) => {
      const pairs = [];
      for (let i = 0; i + 1 < rawHeaders.length; i += 2) {
        pairs.push([rawHeaders[i], rawHeaders[i + 1]]);
      }
      return pairs;
    };

    try {
      const res = await getRaw('/composed');
      assert.equal(res.statusCode, 200);
      assert.equal(res.statusMessage, 'OK');
      assert.equal(res.body, '{"ok":true}');

      const pairs = pairsOf(res.rawHeaders);
      assert.deepEqual(pairs.slice(0, 5), [
        ['Content-Type', 'application/json'],
        ['X-Custom', 'one'],
        ['Set-Cookie', 'a=1; Path=/'],
        ['Set-Cookie', 'b=2; Path=/'],
        ['X-Request-Id', 'req-composed-42']
      ]);
      assert.equal(pairs.filter(([name]) => name.toLowerCase() === 'content-type').length, 1, 'content-type must not be duplicated');
      assert.equal(pairs.some(([name]) => name.toLowerCase() === 'set-cookie'), true);

      const created = await getRaw('/composed-trailing');
      assert.equal(created.statusCode, 201);
      assert.equal(created.statusMessage, 'Created');
      assert.equal(created.body, '{"ok":true}');
      assert.deepEqual(pairsOf(created.rawHeaders).slice(0, 5), pairs.slice(0, 5));
    } finally {
      app.close();
    }
  });

  it('survives throwing getter on headers object in res.send without terminating isolate', async () => {
    const app = dfws.App();

    app.any('/*', (res) => {
      const headers = {};
      Object.defineProperty(headers, 'x-bad-header', {
        get() {
          throw new Error('getter bomb');
        }
      });
      headers['x-safe-header'] = 'valid';
      res.send('200 OK', headers, 'safe body', false);
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/dos-test`);
      const body = await response.text();
      assert.equal(response.status, 200);
      assert.equal(body, 'safe body');
      assert.equal(response.headers.get('x-safe-header'), 'valid');
    } finally {
      app.close();
    }
  });

  it('completes response even with invalid header values in res.send without hanging', async () => {
    const app = dfws.App();

    app.any('/*', (res) => {
      const headers = {
        'x-valid': 'ok',
        'x-invalid-symbol': Symbol('bad'),
        'x-array-with-symbol': ['fine', Symbol('bad-item')],
        'x-subsequent-valid': 'still-sent'
      };
      res.send('200 OK', headers, 'completed body', false);
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/invalid-header-test`);
      const body = await response.text();
      assert.equal(response.status, 200);
      assert.equal(body, 'completed body');
      assert.equal(response.headers.get('x-valid'), 'ok');
      assert.equal(response.headers.get('x-subsequent-valid'), 'still-sent');
    } finally {
      app.close();
    }
  });

  it('handles invalid argument types and type casts safely', () => {
    assert.doesNotThrow(() => {
      dfws.us_listen_socket_close(null);
      dfws.us_listen_socket_close(undefined);
      dfws.us_listen_socket_close(12345);
      dfws.us_listen_socket_close('invalid');
      dfws.us_listen_socket_close({});
    });

    const invalidPort = dfws.us_socket_local_port(null);
    assert.equal(invalidPort, -1);

    const app = dfws.App();
    assert.doesNotThrow(() => {
      app.closeAsync(null);
    });

    const appListenNoCb = dfws.App();
    assert.doesNotThrow(() => {
      appListenNoCb.listen(0);
      appListenNoCb.close();
    });
  });

  it('deallocates app on close and allows idempotent close calls', () => {
    const app = dfws.App();
    assert.doesNotThrow(() => {
      app.close();
      app.close();
      app.close();
    });

    for (let i = 0; i < 20; i++) {
      const tempApp = dfws.App();
      tempApp.close();
    }
  });

  it('allows app instances to be discarded without explicit close', () => {
    for (let i = 0; i < 50; i++) {
      dfws.App();
    }
    if (typeof global.gc === 'function') {
      global.gc();
    }
  });

  it('serves native https traffic on SSLApp using openssl', async () => {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'dfws-ssl-'));
    const keyPath = path.join(tmpDir, 'test.key');
    const certPath = path.join(tmpDir, 'test.crt');

    execSync(`openssl req -x509 -newkey rsa:2048 -nodes -keyout "${keyPath}" -out "${certPath}" -days 1 -subj "/CN=127.0.0.1"`, {
      stdio: 'ignore'
    });

    const sslApp = dfws.SSLApp({
      key_file_name: keyPath,
      cert_file_name: certPath
    });

    sslApp.any('/*', (res, req) => {
      const url = req.getUrl();
      res.cork(() => {
        res.writeStatus('200 OK').writeHeader('Content-Type', 'text/plain');
        res.end(`native-ssl:${url}`);
      });
    });

    const { token: listenToken, port } = await listenEphemeral(sslApp);

    assert.ok(listenToken, 'native listen token must be returned from c++ addon');
    assert.equal(typeof listenToken, 'object', 'native listen token is an external handle');

    try {
      const agent = new https.Agent({ rejectUnauthorized: false });
      const result = await new Promise((resolve, reject) => {
        const req = https.get(`https://127.0.0.1:${port}/ssl-route`, { agent }, (res) => {
          let data = '';
          res.on('data', (chunk) => {
            data += chunk;
          });
          res.on('end', () => {
            resolve({
              statusCode: res.statusCode,
              headers: res.headers,
              body: data
            });
          });
        });
        req.on('error', reject);
      });

      assert.equal(result.statusCode, 200);
      assert.equal(result.body, 'native-ssl:/ssl-route');
      assert.ok(result.headers.date, 'date header must be present on native ssl response');
    } finally {
      sslApp.close();
      if (fs.existsSync(tmpDir)) {
        fs.rmSync(tmpDir, { recursive: true, force: true });
      }
    }
  });

  it('extracts headers object via getHeaders and reads internalized method', async () => {
    const app = dfws.App();
    let capturedHeaders = null;
    let capturedMethod = null;

    app.any('/headers-test', (res, req) => {
      capturedMethod = req.getMethod();
      capturedHeaders = req.getHeaders();
      res.cork(() => {
        res.writeStatus('200 OK');
        res.end('ok');
      });
    });

    const { port } = await listenEphemeral(app);

    try {
      await fetch(`http://127.0.0.1:${port}/headers-test`, {
        method: 'POST',
        headers: {
          'x-custom-one': 'value1',
          'x-custom-two': 'value2'
        }
      });
      assert.equal(capturedMethod, 'post');
      assert.ok(capturedHeaders);
      assert.equal(capturedHeaders['x-custom-one'], 'value1');
      assert.equal(capturedHeaders['x-custom-two'], 'value2');
    } finally {
      app.close();
    }
  });

  it('serves responses with numeric and bigint header values via writeHeader and res.send', async () => {
    const app = dfws.App();

    app.any('/numeric-headers', (res) => {
      res.writeHeader('x-standalone-bigint', 9007199254740993n);
      res.send('200 OK', {
        'x-number-header': 42,
        'x-bigint-header': 1234567890123456789n,
        'x-array-bigint': [100n, 200]
      }, 'ok');
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/numeric-headers`);
      assert.equal(response.status, 200);
      assert.equal(response.headers.get('x-standalone-bigint'), '9007199254740993');
      assert.equal(response.headers.get('x-number-header'), '42');
      assert.equal(response.headers.get('x-bigint-header'), '1234567890123456789');
    } finally {
      app.close();
    }
  });

  it('allows us_listen_socket_close safely after app is closed', async () => {
    const app = dfws.App();
    const { token: listenToken } = await listenEphemeral(app);

    app.close();
    assert.doesNotThrow(() => {
      dfws.us_listen_socket_close(listenToken);
    });
  });

  it('passes utf8 url and query parameters to any callback', async () => {
    const app = dfws.App();
    let capturedUrl = null;
    let capturedQuery = null;

    app.any('/*', (...args) => {
      const [res, , , url, query] = args;
      capturedUrl = url;
      capturedQuery = query;
      res.send('200 OK', 'text/plain', 'ok', false);
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/search?q=%E6%97%A5%E6%9C%AC%E8%AA%9E`);
      assert.equal(response.status, 200);
      assert.equal(response.headers.get('x-content-type-options'), 'nosniff');
      assert.equal(response.headers.get('x-frame-options'), 'DENY');
      assert.equal(capturedUrl, '/search');
      assert.equal(capturedQuery, 'q=%E6%97%A5%E6%9C%AC%E8%AA%9E');
    } finally {
      app.close();
    }
  });

  it('sends multibyte response bodies exceeding stack size without truncation', async () => {
    const app = dfws.App();
    const sample = '日本語テスト'.repeat(400);

    app.any('/*', (res) => {
      res.send('200 OK', 'text/plain; charset=utf-8', sample, false);
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/multibyte`);
      assert.equal(response.status, 200);
      const text = await response.text();
      assert.equal(text, sample);
      assert.equal(Buffer.byteLength(text), Buffer.byteLength(sample));
    } finally {
      app.close();
    }
  });

  it('reuses cached content type headers and url strings cleanly across repeated and colliding requests', async () => {
    const app = dfws.App();
    let retainedReq = null;
    let aliasDuringRepeat = 'unset';
    let aliasChecked = false;
    const seenReqs = [];

    app.any('/*', (res, req, method, url) => {
      seenReqs.push(req);
      if (!retainedReq) {
        retainedReq = req;
      } else if (url === '/json' && !aliasChecked) {
        aliasChecked = true;
        aliasDuringRepeat = retainedReq.getHeader('x-test');
      }
      const ua = req.getHeader('x-test');
      if (url === '/json') {
        res.send('200 OK', 'application/json', JSON.stringify({ url, ua }), false);
        return;
      }
      if (url === '/html') {
        res.send(undefined, 'text/html; charset=utf-8', '<p>ok</p>', false);
        return;
      }
      res.send('200 OK', 'text/plain; charset=utf-8', url, false);
    });

    const { port } = await listenEphemeral(app);

    try {
      const resJson = await fetch(`http://127.0.0.1:${port}/json`, { headers: { 'x-test': 'one' } });
      assert.equal(resJson.status, 200);
      assert.equal(resJson.headers.get('content-type'), 'application/json');
      assert.deepEqual(await resJson.json(), { url: '/json', ua: 'one' });

      assert.equal(retainedReq.getHeader('x-test'), undefined);

      const resHtml = await fetch(`http://127.0.0.1:${port}/html`);
      assert.equal(resHtml.status, 200);
      assert.equal(resHtml.headers.get('content-type'), 'text/html; charset=utf-8');
      assert.equal(await resHtml.text(), '<p>ok</p>');

      for (let i = 0; i < 80; i++) {
        const path = `/route-${i}`;
        const r = await fetch(`http://127.0.0.1:${port}${path}`, { headers: { 'x-test': `v-${i}` } });
        assert.equal(await r.text(), path);
      }

      const resJsonAgain = await fetch(`http://127.0.0.1:${port}/json`, { headers: { 'x-test': 'two' } });
      assert.deepEqual(await resJsonAgain.json(), { url: '/json', ua: 'two' });
      assert.equal(aliasDuringRepeat, undefined);
      assert.equal(new Set(seenReqs).size, seenReqs.length);
    } finally {
      app.close();
    }
  });

  it('returns undefined for absent headers and empty string for absent query parameters', async () => {
    const app = dfws.App();
    let captured = null;

    app.any('/*', (res, req) => {
      captured = {
        missingHeader: req.getHeader('x-does-not-exist'),
        presentHeader: req.getHeader('x-present'),
        emptyHeader: req.getHeader('x-empty'),
        rawQuery: req.getQuery(),
        missingQueryKey: req.getQuery('missing'),
        presentQueryKey: req.getQuery('foo')
      };
      res.send('200 OK', 'text/plain', 'ok', false);
    });

    const { port } = await listenEphemeral(app);

    try {
      await fetch(`http://127.0.0.1:${port}/no-query`, {
        headers: { 'x-present': 'yes', 'x-empty': '' }
      });
      assert.equal(captured.missingHeader, undefined);
      assert.equal(captured.presentHeader, 'yes');
      assert.equal(captured.emptyHeader, '');
      assert.equal(captured.rawQuery, '');
      assert.equal(captured.missingQueryKey, '');
      assert.equal(captured.presentQueryKey, '');

      await fetch(`http://127.0.0.1:${port}/with-query?foo=bar`);
      assert.equal(captured.rawQuery, 'foo=bar');
      assert.equal(captured.presentQueryKey, 'bar');
      assert.equal(captured.missingQueryKey, '');
    } finally {
      app.close();
    }
  });

  it('joins duplicate headers in req.getHeader matching getHeaders delimiters', async () => {
    const app = dfws.App();
    let captured = null;

    app.any('/*', (res, req) => {
      captured = {
        xff: req.getHeader('x-forwarded-for'),
        cookie: req.getHeader('cookie'),
        all: req.getHeaders()
      };
      res.send('200 OK', 'text/plain', 'ok', true);
    });

    const { port } = await listenEphemeral(app);

    try {
      await new Promise((resolve, reject) => {
        const sock = net.connect(port, '127.0.0.1', () => {
          sock.write(
            'GET /dup-headers HTTP/1.1\r\n' +
            'Host: 127.0.0.1\r\n' +
            'X-Forwarded-For: 1.2.3.4\r\n' +
            'X-Forwarded-For: 198.51.100.77\r\n' +
            'Cookie: a=1\r\n' +
            'Cookie: b=2\r\n' +
            'Connection: close\r\n\r\n'
          );
        });
        sock.on('error', reject);
        sock.on('end', resolve);
        sock.resume();
      });

      assert.equal(captured.xff, '1.2.3.4, 198.51.100.77');
      assert.equal(captured.cookie, 'a=1; b=2');
      assert.equal(captured.xff, captured.all['x-forwarded-for']);
      assert.equal(captured.cookie, captured.all['cookie']);
    } finally {
      app.close();
    }
  });

  it('handles websocket upgrade, messaging, compression, and close lifecycle', async () => {
    const app = dfws.App();
    const events = [];

    app.ws('/ws', {
      compression: dfws.SHARED_COMPRESSOR,
      maxPayloadLength: 16 * 1024,
      idleTimeout: 16,
      upgrade: (res, req, context) => {
        events.push('upgrade');
        res.upgrade(
          { tag: 'client-1' },
          req.getHeader('sec-websocket-key'),
          req.getHeader('sec-websocket-protocol'),
          req.getHeader('sec-websocket-extensions'),
          context
        );
      },
      open: (ws) => {
        events.push(`open:${ws.tag}`);
      },
      message: (ws, message, isBinary) => {
        const text = Buffer.from(message).toString('utf8');
        events.push(`message:${text}`);
        ws.send(`echo:${text}`, isBinary, true);
      },
      close: () => {
        events.push('close');
      }
    });

    const { port } = await listenEphemeral(app);

    try {
      const reply = await new Promise((resolve, reject) => {
        let gotMessage = false;
        const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
        ws.addEventListener('open', () => ws.send('hello-ws'));
        ws.addEventListener('message', (ev) => {
          gotMessage = true;
          const data = String(ev.data);
          ws.close();
          resolve(data);
        });
        ws.addEventListener('close', () => {
          if (!gotMessage) reject(new Error('websocket closed before receiving message'));
        });
        ws.addEventListener('error', (err) => reject(err));
      });

      await new Promise((r) => setTimeout(r, 30));
      assert.equal(reply, 'echo:hello-ws');
      assert.deepEqual(events, ['upgrade', 'open:client-1', 'message:hello-ws', 'close']);
    } finally {
      app.close();
    }
  });

  it('streams request body chunks via res.onData', async () => {
    const app = dfws.App();
    const payload = 'chunk-data-'.repeat(8000);
    let receivedChunks = 0;
    let assembled = '';

    app.any('/upload', (res) => {
      const parts = [];
      res.onAborted(() => {});
      res.onData((chunk, isLast) => {
        receivedChunks++;
        parts.push(Buffer.from(chunk));
        if (isLast) {
          assembled = Buffer.concat(parts).toString('utf8');
          res.cork(() => {
            res.writeStatus('200 OK').end(String(assembled.length));
          });
        }
      });
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/upload`, {
        method: 'POST',
        body: payload
      });
      assert.equal(response.status, 200);
      assert.equal(await response.text(), String(payload.length));
      assert.equal(assembled, payload);
      assert.ok(receivedChunks >= 1);
    } finally {
      app.close();
    }
  });

  it('streams response chunks and handles backpressure via res.write and res.onWritable', async () => {
    const app = dfws.App();
    const chunk = 'a'.repeat(16384);
    const totalChunks = 64;

    app.any('/stream', (res) => {
      let sent = 0;
      let aborted = false;
      res.onAborted(() => { aborted = true; });

      const pump = () => {
        if (aborted) return;
        while (sent < totalChunks) {
          const ok = res.write(chunk);
          sent++;
          if (!ok) return;
        }
        res.end();
      };

      res.onWritable(() => {
        pump();
        return true;
      });

      res.cork(() => {
        res.writeStatus('200 OK').writeHeader('Content-Type', 'text/plain');
        pump();
      });
    });

    const { port } = await listenEphemeral(app);

    try {
      const response = await fetch(`http://127.0.0.1:${port}/stream`);
      assert.equal(response.status, 200);
      const body = await response.text();
      assert.equal(body.length, chunk.length * totalChunks);
    } finally {
      app.close();
    }
  });

  it('invokes res.onAborted when client disconnects before response finishes', async () => {
    const app = dfws.App();
    let resolveAborted;
    const abortedPromise = new Promise((resolve) => { resolveAborted = resolve; });

    app.any('/slow', (res) => {
      res.onAborted(() => {
        resolveAborted(true);
      });
    });

    const { port } = await listenEphemeral(app);

    try {
      await new Promise((resolve, reject) => {
        const sock = net.connect(port, '127.0.0.1', () => {
          sock.write('GET /slow HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n');
          setTimeout(() => {
            sock.destroy();
            resolve();
          }, 30);
        });
        sock.on('error', reject);
      });

      const aborted = await Promise.race([
        abortedPromise,
        new Promise((_, reject) => setTimeout(() => reject(new Error('onAborted did not fire')), 2000))
      ]);
      assert.equal(aborted, true);
    } finally {
      app.close();
    }
  });

  it('selects distinct tls certificates per hostname via addServerName', async () => {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'dfws-sni-'));
    const primaryKey = path.join(tmpDir, 'primary.key');
    const primaryCert = path.join(tmpDir, 'primary.crt');
    const altKey = path.join(tmpDir, 'alt.key');
    const altCert = path.join(tmpDir, 'alt.crt');

    execSync(`openssl req -x509 -newkey rsa:2048 -nodes -keyout "${primaryKey}" -out "${primaryCert}" -days 1 -subj "/CN=primary.local"`, { stdio: 'ignore' });
    execSync(`openssl req -x509 -newkey rsa:2048 -nodes -keyout "${altKey}" -out "${altCert}" -days 1 -subj "/CN=alt.local"`, { stdio: 'ignore' });

    const sslApp = dfws.SSLApp({
      key_file_name: primaryKey,
      cert_file_name: primaryCert
    });
    sslApp.addServerName('alt.local', {
      key_file_name: altKey,
      cert_file_name: altCert
    });
    sslApp.any('/*', (res) => {
      res.send('200 OK', 'text/plain', 'sni-ok', false);
    });

    const { port } = await listenEphemeral(sslApp);

    const fetchCertCn = (servername) => new Promise((resolve, reject) => {
      const sock = tls.connect({
        host: '127.0.0.1',
        port,
        servername,
        rejectUnauthorized: false
      }, () => {
        const cert = sock.getPeerCertificate();
        sock.end();
        resolve(cert?.subject?.CN);
      });
      sock.on('error', reject);
    });

    try {
      const primaryCn = await fetchCertCn('primary.local');
      const altCn = await fetchCertCn('alt.local');
      assert.equal(primaryCn, 'primary.local');
      assert.equal(altCn, 'alt.local');
    } finally {
      sslApp.close();
      if (fs.existsSync(tmpDir)) {
        fs.rmSync(tmpDir, { recursive: true, force: true });
      }
    }
  });

  const pipelinedApp = () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      if (url === '/first') {
        res.onAborted(() => {});
        setTimeout(() => {
          res.cork(() => {
            res.writeStatus('200 OK');
            res.end('first-body');
          });
        }, 150);
        return;
      }
      if (url === '/third') {
        res.send('200 OK', 'text/plain', 'third-body', false);
        return;
      }
      const parts = [];
      res.onAborted(() => {});
      res.onData((chunk, isLast) => {
        parts.push(Buffer.from(chunk).toString());
        if (isLast) {
          res.send('200 OK', 'text/plain', `second:${parts.join('')}`, false);
        }
      });
    });
    return app;
  };

  it('serves pipelined chunked requests with both bodies intact', async () => {
    const app = pipelinedApp();
    const { port } = await listenEphemeral(app);
    try {
      const raw = await rawExchange(port,
        'GET /first HTTP/1.1\r\nHost: x\r\n\r\n' +
        'POST /second HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n',
        'second:hello');
      assert.ok(raw.includes('first-body'), raw);
      assert.ok(raw.includes('second:hello'), raw);
      assert.equal((raw.match(/200 OK/g) || []).length, 2, raw);
      assert.ok(!raw.includes('400'), raw);
    } finally {
      app.close();
    }
  });

  it('serves pipelined content-length requests with both bodies intact', async () => {
    const app = pipelinedApp();
    const { port } = await listenEphemeral(app);
    try {
      const raw = await rawExchange(port,
        'GET /first HTTP/1.1\r\nHost: x\r\n\r\n' +
        'POST /second HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello',
        'second:hello');
      assert.ok(raw.includes('first-body'), raw);
      assert.ok(raw.includes('second:hello'), raw);
      assert.equal((raw.match(/200 OK/g) || []).length, 2, raw);
    } finally {
      app.close();
    }
  });

  it('serves segmented pipelined chunked requests whose body arrives after the first response', async () => {
    const app = pipelinedApp();
    const { port } = await listenEphemeral(app);
    const sock = net.connect(port, '127.0.0.1');
    let data = '';
    try {
      sock.on('data', (chunk) => { data += chunk; });
      sock.on('error', () => {});
      await new Promise((resolve) => sock.once('connect', resolve));
      sock.write('GET /first HTTP/1.1\r\nHost: x\r\n\r\nPOST /second HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel');
      await new Promise((r) => setTimeout(r, 600));
      sock.write('lo\r\n0\r\n\r\n');
      const deadline = Date.now() + 4000;
      while (!data.includes('second:hello') && Date.now() < deadline) {
        await new Promise((r) => setTimeout(r, 25));
      }
      assert.ok(data.includes('first-body'), data);
      assert.ok(data.includes('second:hello'), data);
      assert.equal((data.match(/200 OK/g) || []).length, 2, data);
      assert.ok(!data.includes('400'), data);
    } finally {
      sock.destroy();
      app.close();
    }
  });

  it('delivers a corked response before closing when a drained handler throws', async () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      if (url === '/first') {
        res.onAborted(() => {});
        setTimeout(() => {
          res.cork(() => {
            res.writeStatus('200 OK').writeHeader('Content-Type', 'text/plain');
            res.end('first-body');
          });
        }, 150);
        return;
      }
      if (url === '/second') {
        throw new Error('drained boom');
      }
      res.send('200 OK', 'text/plain', 'fresh-ok', false);
    });
    const { port } = await listenEphemeral(app);
    try {
      const raw = await rawExchange(port,
        'GET /first HTTP/1.1\r\nHost: x\r\n\r\nGET /second HTTP/1.1\r\nHost: x\r\n\r\n',
        'first-body');
      assert.ok(raw.includes('first-body'), raw);
      assert.ok(!raw.includes('fresh-ok'), raw);
      const fresh = await fetch(`http://127.0.0.1:${port}/fresh`);
      assert.equal(fresh.status, 200);
      assert.equal(await fresh.text(), 'fresh-ok');
    } finally {
      app.close();
    }
  });

  const runThreeRequestPipeline = async (mode) => {
    const app = pipelinedApp();
    const { port } = await listenEphemeral(app);
    const sock = net.connect(port, '127.0.0.1');
    let data = '';
    try {
      sock.on('data', (chunk) => { data += chunk; });
      sock.on('error', () => {});
      await new Promise((resolve) => sock.once('connect', resolve));
      const midHead = mode === 'chunked'
        ? 'POST /second HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel'
        : 'POST /second HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhel';
      const midTail = mode === 'chunked' ? 'lo\r\n0\r\n\r\n' : 'lo';
      sock.write('GET /first HTTP/1.1\r\nHost: x\r\n\r\n' + midHead);
      await new Promise((r) => setTimeout(r, 700));
      sock.write(midTail + 'GET /third HTTP/1.1\r\nHost: x\r\n\r\n');
      const deadline = Date.now() + 4000;
      while (!data.includes('third-body') && Date.now() < deadline) {
        await new Promise((r) => setTimeout(r, 25));
      }
      return data;
    } finally {
      sock.destroy();
      app.close();
    }
  };

  it('keeps wire order for a segmented chunked middle request followed by a third request', async () => {
    const raw = await runThreeRequestPipeline('chunked');
    const firstIdx = raw.indexOf('first-body');
    const secondIdx = raw.indexOf('second:hello');
    const thirdIdx = raw.indexOf('third-body');
    assert.ok(firstIdx >= 0 && secondIdx > firstIdx && thirdIdx > secondIdx, raw);
    assert.equal((raw.match(/200 OK/g) || []).length, 3, raw);
    assert.ok(!raw.includes('400'), raw);
  });

  it('keeps wire order for a segmented content-length middle request followed by a third request', async () => {
    const raw = await runThreeRequestPipeline('cl');
    const firstIdx = raw.indexOf('first-body');
    const secondIdx = raw.indexOf('second:hello');
    const thirdIdx = raw.indexOf('third-body');
    assert.ok(firstIdx >= 0 && secondIdx > firstIdx && thirdIdx > secondIdx, raw);
    assert.equal((raw.match(/200 OK/g) || []).length, 3, raw);
    assert.ok(!raw.includes('400'), raw);
  });

  it('closes the socket when pipelined queued bytes exceed the cap', async () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      res.onAborted(() => {});
      if (url === '/second') {
        res.onData(() => {});
      }
    });
    const { port } = await listenEphemeral(app);
    const sock = net.connect(port, '127.0.0.1');
    let closed = false;
    let sentMiB = 0;
    try {
      await new Promise((resolve) => sock.once('connect', resolve));
      sock.on('error', () => {});
      const closedPromise = new Promise((resolve) => {
        sock.once('close', () => { closed = true; resolve(); });
        sock.once('end', () => { closed = true; resolve(); });
      });
      const chunkBody = 'x'.repeat(1024 * 1024);
      sock.write('GET /first HTTP/1.1\r\nHost: x\r\n\r\nPOST /second HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n');
      for (let i = 0; i < 20 && !closed; i++) {
        const frame = `100000\r\n${chunkBody}\r\n`;
        sentMiB += 1;
        if (!sock.write(frame)) {
          await Promise.race([
            new Promise((resolve) => sock.once('drain', resolve)),
            closedPromise,
            new Promise((resolve) => setTimeout(resolve, 2000))
          ]);
        }
        await new Promise((resolve) => setTimeout(resolve, 25));
      }
      await Promise.race([closedPromise, new Promise((resolve) => setTimeout(resolve, 3000))]);
      assert.equal(closed, true);
      assert.ok(sentMiB <= 18, `sent ${sentMiB} MiB before close`);
    } finally {
      sock.destroy();
      app.close();
    }
  });

  it('closes the socket and survives when an http handler throws', async () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      if (url === '/boom') {
        throw new Error('handler boom');
      }
      res.send('200 OK', 'text/plain', 'ok', false);
    });
    const { port } = await listenEphemeral(app);
    try {
      await assert.rejects(fetch(`http://127.0.0.1:${port}/boom`));
      const ok = await fetch(`http://127.0.0.1:${port}/ok`);
      assert.equal(ok.status, 200);
      assert.equal(await ok.text(), 'ok');
    } finally {
      app.close();
    }
  });

  it('closes the socket and survives when a websocket message handler throws', async () => {
    const app = dfws.App();
    let serverClose = false;
    app.any('/*', (res) => {
      res.send('200 OK', 'text/plain', 'ok', false);
    });
    app.ws('/ws', {
      upgrade: (res, req, context) => {
        res.upgrade({}, req.getHeader('sec-websocket-key'), req.getHeader('sec-websocket-protocol'), req.getHeader('sec-websocket-extensions'), context);
      },
      message: () => {
        throw new Error('ws boom');
      },
      close: () => {
        serverClose = true;
      }
    });
    const { port } = await listenEphemeral(app);
    try {
      const clientClosed = await new Promise((resolve) => {
        const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
        const timer = setTimeout(() => resolve(false), 3000);
        ws.addEventListener('open', () => ws.send('hi'));
        ws.addEventListener('close', () => { clearTimeout(timer); resolve(true); });
        ws.addEventListener('error', () => {});
      });
      assert.equal(clientClosed, true);
      await new Promise((r) => setTimeout(r, 50));
      assert.equal(serverClose, true);
      const ok = await fetch(`http://127.0.0.1:${port}/ok`);
      assert.equal(ok.status, 200);
    } finally {
      app.close();
    }
  });

  it('rejects invalid websocket numeric options with a type error', () => {
    const withOptions = (options) => {
      const app = dfws.App();
      try {
        app.ws('/ws', options);
      } finally {
        app.close();
      }
    };
    assert.throws(() => withOptions({ idleTimeout: 961 }), TypeError);
    assert.throws(() => withOptions({ idleTimeout: -1 }), TypeError);
    assert.throws(() => withOptions({ idleTimeout: 3 }), TypeError);
    assert.throws(() => withOptions({ maxPayloadLength: -1 }), TypeError);
    assert.throws(() => withOptions({ maxBackpressure: -1 }), TypeError);
    assert.throws(() => withOptions({ get maxPayloadLength() { throw new Error('getter boom'); } }), /getter boom/);
    assert.doesNotThrow(() => withOptions({ idleTimeout: 0, maxPayloadLength: 0, maxBackpressure: 0 }));
    assert.doesNotThrow(() => withOptions({ idleTimeout: 8 }));
    assert.doesNotThrow(() => withOptions({ idleTimeout: 960 }));
    assert.throws(() => withOptions({ compression: -1 }), TypeError);
    assert.throws(() => withOptions({ compression: 65535 }), TypeError);
    assert.doesNotThrow(() => withOptions({ compression: 2 }));
    assert.doesNotThrow(() => withOptions({ compression: 99 }));
    assert.doesNotThrow(() => withOptions({ compression: 144 }));
    assert.doesNotThrow(() => withOptions({ compression: dfws.DISABLED }));
    assert.doesNotThrow(() => withOptions({ compression: dfws.SHARED_COMPRESSOR }));
    assert.doesNotThrow(() => withOptions({ compression: 145 }));
  });

  it('rejects a forged websocket context in res.upgrade', async () => {
    const app = dfws.App();
    let upgradeError = null;
    let listenToken = null;
    app.ws('/ws', {
      upgrade: (res, req) => {
        res.onAborted(() => {});
        try {
          res.upgrade({}, req.getHeader('sec-websocket-key'), '', '', listenToken);
        } catch (err) {
          upgradeError = err;
          res.close();
        }
      },
      message: () => {}
    });
    const { token, port } = await listenEphemeral(app);
    listenToken = token;
    try {
      await new Promise((resolve) => {
        const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
        const timer = setTimeout(resolve, 3000);
        ws.addEventListener('close', () => { clearTimeout(timer); resolve(); });
        ws.addEventListener('error', () => { clearTimeout(timer); resolve(); });
      });
      assert.ok(upgradeError, 'expected res.upgrade to throw');
      assert.match(upgradeError.message, /invalid websocket context/);
    } finally {
      app.close();
    }
  });

  it('rejects invalid res.upgrade arguments', async () => {
    const app = dfws.App();
    let upgradeError = null;
    let shortError = null;
    let userDataError = null;
    app.ws('/ws', {
      upgrade: (res, req) => {
        res.onAborted(() => {});
        try {
          res.upgrade({});
        } catch (err) {
          shortError = err;
        }
        try {
          res.upgrade('nope', req.getHeader('sec-websocket-key'), '', '', 'not-an-external');
        } catch (err) {
          userDataError = err;
        }
        try {
          res.upgrade({}, req.getHeader('sec-websocket-key'), '', '', 'not-an-external');
        } catch (err) {
          upgradeError = err;
          res.close();
        }
      },
      message: () => {}
    });
    const { port } = await listenEphemeral(app);
    try {
      await new Promise((resolve) => {
        const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
        const timer = setTimeout(resolve, 3000);
        ws.addEventListener('close', () => { clearTimeout(timer); resolve(); });
        ws.addEventListener('error', () => { clearTimeout(timer); resolve(); });
      });
      assert.ok(shortError, 'expected short res.upgrade to throw');
      assert.match(shortError.message, /upgrade requires/);
      assert.ok(userDataError, 'expected non object userData to throw');
      assert.match(userDataError.message, /userData must be an object/);
      assert.ok(upgradeError, 'expected res.upgrade to throw');
      assert.match(upgradeError.message, /invalid websocket context/);
    } finally {
      app.close();
    }
  });

  it('delivers the response when the app closes inside its own handler', async () => {
    const app = dfws.App();
    app.any('/*', (res) => {
      res.send('200 OK', 'text/plain', 'before-close', false);
      app.close();
    });
    const { port } = await listenEphemeral(app);
    const response = await fetch(`http://127.0.0.1:${port}/x`);
    assert.equal(response.status, 200);
    assert.equal(await response.text(), 'before-close');
    await new Promise((r) => setTimeout(r, 50));
  });

  it('survives closing the app inside the listen callback', async () => {
    const app = dfws.App();
    const token = await new Promise((resolve) => {
      app.listen(0, (listenToken) => {
        app.close();
        resolve(listenToken);
      });
    });
    assert.ok(token);
    await new Promise((r) => setTimeout(r, 50));
  });

  it('rejects addServerName calls with missing or unloadable tls files', async () => {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'dfws-sni-bad-'));
    const keyPath = path.join(tmpDir, 'primary.key');
    const certPath = path.join(tmpDir, 'primary.crt');
    execSync(`openssl req -x509 -newkey rsa:2048 -nodes -keyout "${keyPath}" -out "${certPath}" -days 1 -subj "/CN=primary.local"`, { stdio: 'ignore' });
    const garbageCert = path.join(tmpDir, 'garbage.crt');
    fs.writeFileSync(garbageCert, 'not a certificate');
    const otherKeyPath = path.join(tmpDir, 'other.key');
    const otherCertPath = path.join(tmpDir, 'other.crt');
    execSync(`openssl req -x509 -newkey rsa:2048 -nodes -keyout "${otherKeyPath}" -out "${otherCertPath}" -days 1 -subj "/CN=other.local"`, { stdio: 'ignore' });
    const garbageCa = path.join(tmpDir, 'garbage.ca');
    fs.writeFileSync(garbageCa, 'not a ca chain');
    const emptyCertPath = path.join(tmpDir, 'empty.crt');
    fs.writeFileSync(emptyCertPath, '');
    const sslApp = dfws.SSLApp({
      key_file_name: keyPath,
      cert_file_name: certPath
    });
    try {
      assert.throws(() => sslApp.addServerName('alt.local', {
        key_file_name: path.join(tmpDir, 'missing.key'),
        cert_file_name: path.join(tmpDir, 'missing.crt')
      }), /alt\.local/);
      assert.throws(() => sslApp.addServerName('alt.local', {
        key_file_name: keyPath,
        cert_file_name: garbageCert
      }), /alt\.local/);
      assert.throws(() => sslApp.addServerName('alt.local', {
        key_file_name: otherKeyPath,
        cert_file_name: certPath
      }), /do not match/);
      assert.throws(() => sslApp.addServerName('alt.local', {
        key_file_name: keyPath,
        cert_file_name: certPath,
        ca_file_name: garbageCa
      }), /ca file/);
      assert.throws(() => sslApp.addServerName('alt.local', {
        key_file_name: keyPath,
        cert_file_name: emptyCertPath
      }), /cert file is empty/);
      assert.doesNotThrow(() => sslApp.addServerName('alt.local', {
        key_file_name: keyPath,
        cert_file_name: certPath
      }));
    } finally {
      sslApp.close();
      if (fs.existsSync(tmpDir)) {
        fs.rmSync(tmpDir, { recursive: true, force: true });
      }
    }
  });

  it('detaches retained onData and websocket message buffers after the callback', async () => {
    const app = dfws.App();
    let retainedChunk = null;
    let copiedChunk = null;
    let retainedMessage = null;
    let copiedMessage = null;
    app.any('/upload', (res) => {
      res.onAborted(() => {});
      res.onData((chunk, isLast) => {
        retainedChunk = chunk;
        copiedChunk = Buffer.from(chunk).toString();
        if (isLast) {
          res.send('200 OK', 'text/plain', 'done', false);
        }
      });
    });
    app.ws('/ws', {
      upgrade: (res, req, context) => {
        res.upgrade({}, req.getHeader('sec-websocket-key'), '', '', context);
      },
      message: (ws, message) => {
        retainedMessage = message;
        copiedMessage = Buffer.from(message).toString();
        ws.send('echo', false, false);
      }
    });
    const { port } = await listenEphemeral(app);
    try {
      const response = await fetch(`http://127.0.0.1:${port}/upload`, { method: 'POST', body: 'hello-owned' });
      assert.equal(response.status, 200);
      await response.text();
      assert.equal(copiedChunk, 'hello-owned');
      assert.equal(retainedChunk.byteLength, 0);
      assert.throws(() => Buffer.from(retainedChunk));

      await new Promise((resolve, reject) => {
        const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
        const timer = setTimeout(() => reject(new Error('websocket echo timeout')), 3000);
        ws.addEventListener('open', () => ws.send('ws-owned'));
        ws.addEventListener('message', () => { clearTimeout(timer); ws.close(); resolve(); });
        ws.addEventListener('error', (err) => { clearTimeout(timer); reject(err); });
      });
      assert.equal(copiedMessage, 'ws-owned');
      assert.equal(retainedMessage.byteLength, 0);
      assert.throws(() => Buffer.from(retainedMessage));
    } finally {
      app.close();
    }
  });

  it('preserves handler-set security headers in string-branch res.send responses', async () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      if (url === '/both') {
        res.writeHeader('X-Frame-Options', 'SAMEORIGIN');
        res.writeHeader('x-content-type-options', 'custom');
      } else if (url === '/xfo') {
        res.writeHeader('X-Frame-Options', 'SAMEORIGIN');
      }
      res.send('200 OK', 'text/plain', 'ok', false);
    });
    const { port } = await listenEphemeral(app);
    try {
      const both = await fetch(`http://127.0.0.1:${port}/both`);
      assert.equal(both.headers.get('x-frame-options'), 'SAMEORIGIN');
      assert.equal(both.headers.get('x-content-type-options'), 'custom');
      await both.text();

      const xfo = await fetch(`http://127.0.0.1:${port}/xfo`);
      assert.equal(xfo.headers.get('x-frame-options'), 'SAMEORIGIN');
      assert.equal(xfo.headers.get('x-content-type-options'), 'nosniff');
      await xfo.text();

      const plain = await fetch(`http://127.0.0.1:${port}/plain`);
      assert.equal(plain.headers.get('x-frame-options'), 'DENY');
      assert.equal(plain.headers.get('x-content-type-options'), 'nosniff');
      await plain.text();
    } finally {
      app.close();
    }
  });

  it('delivers the corked predecessor response when a drained pipelined handler throws', async () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      if (url === '/first') {
        res.onAborted(() => {});
        setTimeout(() => {
          res.send('200 OK', 'text/plain', 'first-body', false);
        }, 300);
        return;
      }
      if (url === '/second') {
        throw new Error('second boom');
      }
      res.send('200 OK', 'text/plain', 'ok', false);
    });
    const { port } = await listenEphemeral(app);
    const sock = net.connect(port, '127.0.0.1');
    let data = '';
    let closed = false;
    try {
      sock.on('data', (chunk) => { data += chunk; });
      sock.on('error', () => {});
      const closedPromise = new Promise((resolve) => {
        sock.once('close', () => { closed = true; resolve(); });
        sock.once('end', () => { closed = true; resolve(); });
      });
      await new Promise((resolve) => sock.once('connect', resolve));
      sock.write('GET /first HTTP/1.1\r\nHost: x\r\n\r\nGET /second HTTP/1.1\r\nHost: x\r\n\r\n');
      await Promise.race([closedPromise, new Promise((resolve) => setTimeout(resolve, 3000))]);
      assert.equal(closed, true);
      assert.ok(data.includes('first-body'), data);
      const fresh = await fetch(`http://127.0.0.1:${port}/ok`);
      assert.equal(fresh.status, 200);
      assert.equal(await fresh.text(), 'ok');
    } finally {
      sock.destroy();
      app.close();
    }
  });

  it('keeps handler-set security headers when a pipelined successor parses before an async send', async () => {
    const app = dfws.App();
    app.any('/*', (res, req, method, url) => {
      if (url === '/first') {
        res.onAborted(() => {});
        res.writeHeader('X-Frame-Options', 'SAMEORIGIN');
        setTimeout(() => {
          res.send('200 OK', 'text/plain', 'first-body', false);
        }, 350);
        return;
      }
      res.send('200 OK', 'text/plain', 'second-body', false);
    });
    const { port } = await listenEphemeral(app);
    try {
      const raw = await rawExchange(port,
        'GET /first HTTP/1.1\r\nHost: x\r\n\r\nGET /second HTTP/1.1\r\nHost: x\r\n\r\n',
        'second-body');
      const splitIdx = raw.indexOf('HTTP/1.1', 10);
      assert.ok(splitIdx > 0, raw);
      const firstPart = raw.slice(0, splitIdx);
      const secondPart = raw.slice(splitIdx);
      assert.ok(firstPart.includes('X-Frame-Options: SAMEORIGIN'), firstPart);
      assert.ok(!firstPart.includes('DENY'), firstPart);
      assert.ok(firstPart.includes('X-Content-Type-Options: nosniff'), firstPart);
      assert.ok(secondPart.includes('X-Frame-Options: DENY'), secondPart);
      assert.ok(secondPart.includes('X-Content-Type-Options: nosniff'), secondPart);
    } finally {
      app.close();
    }
  });
});