// SPDX-License-Identifier: GPL-3.0-or-later
// End-to-end SQLite regression tests for tools/report-worker/src/index.js and schema.sql.
// Run with: node --test tools/report-worker/test/worker.test.mjs

import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import test from 'node:test';
import { DatabaseSync } from 'node:sqlite';
import { fileURLToPath } from 'node:url';

import worker from '../src/index.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const SCHEMA_SQL = fs.readFileSync(path.join(ROOT, 'schema.sql'), 'utf8');
const ADMIN_TOKEN = 'test-admin-token-0123456789abcdef';

function makeD1(sqlite) {
  return {
    prepare(sql) {
      let binds = [];
      return {
        bind(...args) {
          binds = args;
          return this;
        },
        async run() {
          const info = sqlite.prepare(sql).run(...binds);
          return { meta: { changes: Number(info.changes || 0) } };
        },
        async first() {
          return sqlite.prepare(sql).get(...binds) ?? null;
        },
        async all() {
          return { results: sqlite.prepare(sql).all(...binds) };
        },
      };
    },
  };
}

function makeHarness() {
  const db = new DatabaseSync(':memory:');
  db.exec(SCHEMA_SQL);
  const env = {
    ADMIN_TOKEN,
    REPORTS_DB: makeD1(db),
    REPORTS_BUCKET: {
      put: async () => {},
      get: async () => null,
      delete: async () => {},
    },
  };

  async function call(urlPath, { method = 'GET', body, headers = {}, ip = '203.0.113.10' } = {}) {
    const reqHeaders = { 'cf-connecting-ip': ip, ...headers };
    const req = new Request(`https://worker.test${urlPath}`, {
      method,
      headers: reqHeaders,
      body: body !== undefined ? (typeof body === 'string' ? body : JSON.stringify(body)) : undefined,
    });
    const res = await worker.fetch(req, env);
    return { status: res.status, data: await res.json() };
  }

  return { db, env, call };
}

test('GET /health returns ok and current UTC day', async () => {
  const { call } = makeHarness();
  const serverDay = new Date().toISOString().slice(0, 10);
  const res = await call('/health');
  assert.equal(res.status, 200);
  assert.equal(res.data.ok, true);
  assert.equal(res.data.day, serverDay);
});

test('POST /v1/ping aggregates counters, validates day bounds, and normalizes dimensions', async () => {
  const { call } = makeHarness();
  const serverDay = new Date().toISOString().slice(0, 10);
  const yesterday = new Date(Date.now() - 86_400_000).toISOString().slice(0, 10);
  const tomorrow = new Date(Date.now() + 86_400_000).toISOString().slice(0, 10);

  let r = await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.1',
    body: { build_id: '0.6.0', os: 'windows', gpu_vendor: 'nvidia', day: serverDay, new_build: true, new_day: true, new_week: true },
  });
  assert.equal(r.status, 202);
  assert.deepEqual(r.data, { ok: true, day: serverDay });

  // Returning player on same bucket increments only daily_active.
  r = await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.2',
    body: { build_id: '0.6.0', os: 'Windows', gpu_vendor: 'NVIDIA', day: serverDay, new_build: false, new_day: true, new_week: false },
  });
  assert.equal(r.status, 202);
  assert.equal(r.data.day, serverDay);

  // Yesterday and tomorrow (+/-1 day) are accepted verbatim for midnight-straddling uploads.
  r = await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.3',
    body: { build_id: '0.6.1', os: 'linux', gpu_vendor: 'amd', day: yesterday, new_build: true, new_day: true, new_week: true },
  });
  assert.equal(r.status, 202);
  assert.equal(r.data.day, yesterday);

  r = await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.4',
    body: { build_id: '0.6.1', os: 'linux', gpu_vendor: 'amd', day: tomorrow, new_day: true },
  });
  assert.equal(r.status, 202);
  assert.equal(r.data.day, tomorrow);

  // Far-past, invalid calendar dates, and unknown OS/GPU values clamp/normalize safely.
  r = await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.5',
    body: { build_id: '0.6.2', os: 'solaris', gpu_vendor: '3dfx', day: '2020-01-01', new_day: true },
  });
  assert.equal(r.status, 202);
  assert.equal(r.data.day, serverDay);

  r = await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.6',
    body: { build_id: '0.6.2', os: 'solaris', gpu_vendor: '3dfx', day: '2026-02-31', new_day: true },
  });
  assert.equal(r.status, 202);
  assert.equal(r.data.day, serverDay);

  const auth = { authorization: `Bearer ${ADMIN_TOKEN}` };
  const stats = await call('/v1/stats', { headers: auth });
  assert.equal(stats.status, 200);
  assert.equal(stats.data.stats.length, 4);

  const v60 = stats.data.stats.find((x) => x.build_id === '0.6.0');
  assert.deepEqual(v60, {
    day: serverDay,
    build_id: '0.6.0',
    os: 'windows',
    gpu_vendor: 'nvidia',
    new_players: 1,
    daily_active: 2,
    weekly_active: 1,
  });

  const v62 = stats.data.stats.find((x) => x.build_id === '0.6.2');
  assert.deepEqual(v62, {
    day: serverDay,
    build_id: '0.6.2',
    os: 'unknown',
    gpu_vendor: 'unknown',
    new_players: 0,
    daily_active: 2,
    weekly_active: 0,
  });
});

test('POST /v1/ping rejected requests never mutate usage_daily or rate limits', async () => {
  const { db, call } = makeHarness();

  const cases = [
    { body: '', expected: 400 },
    { body: '{not json', expected: 400 },
    { body: '[]', expected: 400 },
    { body: { build_id: '', os: 'windows', gpu_vendor: 'nvidia', new_day: true }, expected: 400 },
    { body: { build_id: '0.6.0', os: 'windows', gpu_vendor: 'nvidia', new_build: false, new_day: false, new_week: false }, expected: 400 },
    { body: 'x'.repeat(2048), expected: 413 },
  ];

  for (const c of cases) {
    const res = await call('/v1/ping', { method: 'POST', body: c.body });
    assert.equal(res.status, c.expected);
  }

  const usageCount = db.prepare('SELECT COUNT(*) AS n FROM usage_daily').get();
  const limitCount = db.prepare('SELECT COUNT(*) AS n FROM rate_limits').get();
  assert.equal(Number(usageCount.n), 0);
  assert.equal(Number(limitCount.n), 0);
});

test('POST /v1/ping enforces per-IP daily limit boundary without mutating counts on 429', async () => {
  const { db, call } = makeHarness();

  for (let i = 0; i < 20; i++) {
    const res = await call('/v1/ping', {
      method: 'POST',
      ip: '198.51.100.7',
      body: { build_id: '0.6.0', os: 'linux', gpu_vendor: 'amd', new_day: true },
    });
    assert.equal(res.status, 202, `ping #${i + 1} should succeed`);
  }

  // 21st ping from the same IP is rejected and does not increment usage_daily.
  const blocked = await call('/v1/ping', {
    method: 'POST',
    ip: '198.51.100.7',
    body: { build_id: '0.6.0', os: 'linux', gpu_vendor: 'amd', new_day: true },
  });
  assert.equal(blocked.status, 429);

  const rowBeforeOther = db.prepare('SELECT daily_active FROM usage_daily WHERE build_id = ?').get('0.6.0');
  assert.equal(Number(rowBeforeOther.daily_active), 20);

  // A different IP is unaffected by the first IP's limit.
  const otherIp = await call('/v1/ping', {
    method: 'POST',
    ip: '198.51.100.8',
    body: { build_id: '0.6.0', os: 'linux', gpu_vendor: 'amd', new_day: true },
  });
  assert.equal(otherIp.status, 202);

  const rowAfterOther = db.prepare('SELECT daily_active FROM usage_daily WHERE build_id = ?').get('0.6.0');
  assert.equal(Number(rowAfterOther.daily_active), 21);
});

test('GET /v1/stats requires admin auth and supports filters and pagination', async () => {
  const { call } = makeHarness();
  const serverDay = new Date().toISOString().slice(0, 10);
  const yesterday = new Date(Date.now() - 86_400_000).toISOString().slice(0, 10);

  assert.equal((await call('/v1/stats')).status, 401);
  assert.equal((await call('/v1/stats', { headers: { authorization: 'Bearer wrong-token' } })).status, 401);

  await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.20',
    body: { build_id: '0.6.0', os: 'windows', gpu_vendor: 'nvidia', day: yesterday, new_build: true, new_day: true, new_week: true },
  });
  await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.21',
    body: { build_id: '0.6.1', os: 'linux', gpu_vendor: 'amd', day: serverDay, new_build: true, new_day: true, new_week: true },
  });
  await call('/v1/ping', {
    method: 'POST',
    ip: '203.0.113.22',
    body: { build_id: '0.6.1', os: 'windows', gpu_vendor: 'intel', day: serverDay, new_build: true, new_day: true, new_week: true },
  });

  const auth = { authorization: `Bearer ${ADMIN_TOKEN}` };

  const filtered = await call(`/v1/stats?since=${serverDay}&os=WINDOWS&gpu_vendor=INTEL&build_id=0.6`, { headers: auth });
  assert.equal(filtered.status, 200);
  assert.equal(filtered.data.stats.length, 1);
  assert.equal(filtered.data.stats[0].build_id, '0.6.1');
  assert.equal(filtered.data.stats[0].gpu_vendor, 'intel');

  const page1 = await call('/v1/stats?limit=2&offset=0', { headers: auth });
  const page2 = await call('/v1/stats?limit=2&offset=2', { headers: auth });
  assert.equal(page1.data.stats.length, 2);
  assert.equal(page2.data.stats.length, 1);
  assert.equal(page2.data.stats[0].day, yesterday);
});
