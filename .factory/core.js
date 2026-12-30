/* Factory engine. Pure functions, no dependencies, no clock: every call takes `now`.
   The same file runs in the browser (window.Factory) and in Node (globalThis.Factory). */
(function (root) {
  'use strict';
  const HOUR = 36e5, DAY = 864e5, WINDOW_DAYS = 28;
  const STAGES = ['plan', 'design', 'build', 'verify', 'release', 'operate', 'learn'];

  /* ---------- policy: one table, by tier ---------- */
  const TIERS = {
    1: { slo: 99.95, approvals: 2, canary: [5, 25, 50], bakeMin: 30, drillDays: 90, loadDays: 90, designReview: true },
    2: { slo: 99.9, approvals: 1, canary: [10, 50], bakeMin: 15, drillDays: 180, loadDays: 180, designReview: true },
    3: { slo: 99.5, approvals: 1, canary: [50], bakeMin: 10, drillDays: 365, loadDays: 365, designReview: false },
  };
  const POLICY = {
    carefulBelow: 0.25,          // error budget left: below this, releases slow down
    autoBelow: 40, sreFrom: 65,  // risk score routes
    largeChange: 400,            // lines
    stuckDays: 5,
    featureTypes: ['feature', 'story', 'task'],
    neverWaive: ['M1', 'M4', 'R1'],
  };
  const LATENCY_BUCKETS = [5, 10, 25, 50, 75, 100, 250, 500, 750, 1000, 2500, 5000, 7500, 10000];

  /* ---------- factory.yaml: a small YAML subset (maps, scalars, lists, comments) ---------- */
  function parseYaml(text) {
    const lines = [];
    String(text).replace(/\t/g, '  ').split(/\r?\n/).forEach((raw, i) => {
      const s = stripComment(raw);
      if (s.trim() && s.trim() !== '---') lines.push({ indent: s.match(/^ */)[0].length, text: s.trim(), n: i + 1 });
    });
    let p = 0;
    function block(indent) {
      if (lines[p].text.startsWith('- ')) {
        const list = [];
        while (p < lines.length && lines[p].indent === indent && lines[p].text.startsWith('- ')) list.push(scalar(lines[p++].text.slice(2)));
        return list;
      }
      const map = {};
      while (p < lines.length && lines[p].indent === indent) {
        const l = lines[p], m = l.text.match(/^([A-Za-z_][\w-]*):(?:\s+(.*))?$/);
        if (!m) throw new Error(`Line ${l.n}: expected "key: value"`);
        if (Object.hasOwn(map, m[1])) throw new Error(`Line ${l.n}: "${m[1]}" appears twice`);
        p++;
        if (m[2] !== undefined && m[2] !== '') map[m[1]] = scalar(m[2]);
        else if (p < lines.length && lines[p].indent > indent) map[m[1]] = block(lines[p].indent);
        else map[m[1]] = null;
      }
      if (p < lines.length && lines[p].indent > indent) throw new Error(`Line ${lines[p].n}: unexpected indent`);
      return map;
    }
    if (!lines.length) return {};
    const out = block(lines[0].indent);
    if (p < lines.length) throw new Error(`Line ${lines[p].n}: unexpected indent`);
    return out;
  }
  function stripComment(s) {
    let q = null;
    for (let i = 0; i < s.length; i++) {
      const c = s[i];
      if (q) { if (c === q) q = null; } else if (c === '"' || c === "'") q = c;
      else if (c === '#' && (i === 0 || /\s/.test(s[i - 1]))) return s.slice(0, i);
    }
    return s;
  }
  function scalar(v) {
    v = v.trim();
    if (/^\[.*\]$/.test(v)) return v.slice(1, -1).split(',').map(x => x.trim()).filter(Boolean).map(scalar);
    if (/^(".*"|'.*')$/.test(v)) return v.slice(1, -1);
    if (v === 'true') return true;
    if (v === 'false') return false;
    if (/^-?\d+(\.\d+)?$/.test(v)) return Number(v);
    return v;
  }

  /* Five required lines; everything else gets a tier default. */
  function readConfig(input) {
    const errors = [], defaults = [];
    let c;
    try { c = typeof input === 'string' ? parseYaml(input) : input; } catch (e) { return { errors: [e.message], defaults, config: null }; }
    if (!c || typeof c !== 'object' || Array.isArray(c)) return { errors: ['The file must be a set of "key: value" lines'], defaults, config: null };
    const issues = c.tickets === 'github';
    if (c.tickets !== undefined && !['github', 'jira'].includes(c.tickets)) errors.push('tickets: use github or jira');
    if (issues) c = { ...c, jira: c.key ?? String(c.service || '').replace(/[^a-z0-9]/g, '').slice(0, 10).toUpperCase() };
    for (const k of ['service', 'owner', 'tier', 'repo', 'jira']) if (c[k] === undefined || c[k] === null || c[k] === '') errors.push(`Add "${k}:"`);
    if (c.service && !/^[a-z][a-z0-9-]{1,39}$/.test(c.service)) errors.push('service: use lower-case letters, digits and hyphens');
    if (c.repo && !/^[\w.-]+\/[\w.-]+$/.test(c.repo)) errors.push('repo: write it as owner/name');
    if (c.jira && !/^[A-Z][A-Z0-9]{1,9}$/.test(c.jira)) errors.push(`${issues ? 'key' : 'jira'}: use the project key, for example PAY`);
    if (c.owner && !/^[\w .-]{1,60}$/.test(c.owner)) errors.push('owner: use letters, digits, spaces, dots and hyphens');
    if (c.tier && !TIERS[c.tier]) errors.push('tier: use 1 (critical), 2 (important) or 3 (standard)');
    const slo = c.slo || {}, t = TIERS[c.tier] || TIERS[3];
    const def = (v, d, name) => { if (v === undefined || v === null) { if (name) defaults.push(name); return d; } return v; };
    const availability = def(slo.availability, t.slo, `availability target ${t.slo}%`);
    if (!(availability >= 90 && availability < 100)) errors.push('slo.availability: use a percentage from 90 up to, but not including, 100');
    let latency = def(slo.latency_ms, 250, c.kind === 'process' ? null : 'latency objective 250 ms');
    if (!(latency > 0 && latency <= 10000)) errors.push('slo.latency_ms: use 1 to 10000');
    else if (!LATENCY_BUCKETS.includes(latency)) { const up = LATENCY_BUCKETS.find(b => b >= latency); defaults.push(`latency objective rounded from ${latency} to ${up} ms, the nearest standard histogram bucket`); latency = up; }
    const latencyTarget = def(slo.latency_target, 99, c.kind === 'process' ? null : '99% of requests within the latency objective');
    if (!(latencyTarget >= 50 && latencyTarget < 100)) errors.push('slo.latency_target: use a percentage from 50 up to, but not including, 100');
    if (c.oncall && !/^[#@\w][\w .@-]{0,59}$/.test(c.oncall)) errors.push('oncall: use a team or channel name');
    const kind = def(c.kind, 'http', 'a web service (kind: http)');
    if (!['http', 'process'].includes(kind)) errors.push('kind: use http, or process for anything that is not a web service');
    const gate = def(c.gate, 'enforce', 'the release gate is on (gate: enforce)');
    if (!['watch', 'enforce'].includes(gate)) errors.push('gate: use watch (report only) or enforce');
    const metric = /^[a-zA-Z_:][a-zA-Z0-9_:]{0,99}$/, good = slo.good || 'service_level_good_total', total = slo.total || 'service_level_total';
    if (!metric.test(good) || !metric.test(total)) errors.push('slo.good and slo.total: use metric names');
    const sre = c.sre == null ? [] : [].concat(c.sre).map(String);
    if (sre.some(x => !/^[A-Za-z0-9][A-Za-z0-9-]{0,38}$/.test(x))) errors.push('sre: list GitHub user names');
    const windowRule = def(c.change_window, 'any', 'releases allowed at any time');
    if (windowRule !== 'any' && !parseWindow(windowRule)) errors.push('change_window: use "any" or "closed 08:00-16:30 Europe/London"');
    const deps = c.depends_on == null ? [] : [].concat(c.depends_on);
    if (deps.some(d => !/^[a-z][a-z0-9-]{1,39}$/.test(d))) errors.push('depends_on: list service names');
    if (errors.length) return { errors, defaults, config: null };
    return {
      errors, defaults,
      config: {
        service: c.service, owner: c.owner, tier: Number(c.tier), repo: c.repo, jira: c.jira,
        slo: { availability, latencyMs: latency, latencyTarget, good, total }, oncall: def(c.oncall, `${c.owner}-oncall`, `on-call route ${c.owner}-oncall`),
        changeWindow: windowRule, dependsOn: deps, kind, gate, tickets: issues ? 'github' : 'jira', sre,
      },
    };
  }
  function parseWindow(rule) {
    const m = String(rule).match(/^closed (\d\d):(\d\d)-(\d\d):(\d\d) ([\w/+-]+)$/);
    if (!m) return null;
    try { new Intl.DateTimeFormat('en-GB', { timeZone: m[5] }); } catch { return null; }
    return { from: +m[1] * 60 + +m[2], to: +m[3] * 60 + +m[4], zone: m[5], until: `${m[3]}:${m[4]}` };
  }
  function windowState(rule, now) {
    const w = parseWindow(rule);
    if (!w) return { open: true, why: 'No restricted hours' };
    const parts = Object.fromEntries(new Intl.DateTimeFormat('en-GB', { timeZone: w.zone, weekday: 'short', hour: '2-digit', minute: '2-digit', hourCycle: 'h23' }).formatToParts(now).map(x => [x.type, x.value]));
    const min = +parts.hour * 60 + +parts.minute, weekday = !['Sat', 'Sun'].includes(parts.weekday);
    return weekday && min >= w.from && min < w.to ? { open: false, why: `Closed until ${w.until} ${w.zone}` } : { open: true, why: 'Outside the closed hours' };
  }

  /* ---------- projection: events in, one connected picture out ---------- */
  const keyIn = s => (String(s || '').match(/\b[A-Z][A-Z0-9]{1,9}-\d+\b/) || [null])[0];
  /* The ticket a change belongs to. With GitHub Issues, "Closes #12" or "#12" in the title means PREFIX-12. */
  const workKey = (cfg, title, body, branch) => {
    const direct = keyIn(title) || keyIn(String(branch || '').toUpperCase());
    if (direct || cfg?.tickets !== 'github') return direct || keyIn(body);
    const n = String(title || '').match(/#(\d+)/) || String(body || '').match(/\b(?:close[sd]?|fix(?:e[sd])?|resolve[sd]?|part of)\s+#(\d+)/i);
    return n ? `${cfg.jira}-${n[1]}` : null;
  };
  const freshChange = (id, repo) => ({ id, repo, number: null, title: id, work: null, service: null, author: null, agent: false, size: 0, migration: false, rules: false, openedAt: null, firstCommitAt: null, head: null, mergeSha: null, mergedAt: null, approvals: [], checks: {}, artifact: null, releaseApprovals: [], deploys: [] });

  function project(events) {
    const s = { services: {}, work: {}, changes: {}, deploys: {}, incidents: {}, actions: {}, waivers: [], events: [], orphans: 0 };
    const seen = new Set(), bySha = {}, waiting = {};
    const svcOfRepo = {};
    const service = n => n && (s.services[n] ||= { name: n, registered: false, config: null, samples: [], drills: [], loadTests: [], packAt: null, runbookAt: null });
    const work = k => (s.work[k] ||= { key: k, title: k, type: 'task', status: 'Unknown', service: null, createdAt: null, criteria: false, design: null, changes: [], movedAt: null, assignee: null });
    const change = d => {
      const id = d.change || `${d.repo}#${d.number}`;
      const c = (s.changes[id] ||= freshChange(id, d.repo));
      if (d.repo && !c.service) c.service = svcOfRepo[d.repo] || null;
      return c;
    };
    const claimSha = (c, sha) => {
      if (!sha) return;
      const k = `${c.repo}@${sha}`;
      bySha[k] = c;
      for (const e of waiting[k] || []) apply(e);
      delete waiting[k];
    };
    const forSha = e => {
      const d = e.data;
      if (d.change || d.number) return change(d);
      const k = `${d.repo}@${d.sha}`;
      if (bySha[k]) return bySha[k];
      (waiting[k] ||= []).push(e);
      return null;
    };
    const linkWork = (c, key) => {
      if (!key || c.work === key) return;
      c.work = key;
      const w = work(key);
      if (!w.changes.includes(c.id)) w.changes.push(c.id);
      if (!w.service) w.service = c.service;
    };
    const apply = e => {
      const d = e.data || {}, at = e.time;
      switch (e.type) {
        case 'service.registered': {
          const v = service(d.config.service); v.registered = true; v.config = d.config; v.registeredAt ||= at;
          svcOfRepo[d.config.repo] = d.config.service;
          for (const c of Object.values(s.changes)) if (c.repo === d.config.repo) { c.service = d.config.service; if (c.work && !s.work[c.work].service) s.work[c.work].service = c.service; }
          for (const w of Object.values(s.work)) if (!w.service && w.key.startsWith(d.config.jira + '-')) w.service = d.config.service;
          break;
        }
        case 'pack.installed': service(d.service).packAt = at; break;
        case 'runbook.reviewed': service(d.service).runbookAt = at; break;
        case 'drill.finished': service(d.service).drills.push({ at, ok: d.ok, by: d.by, minutes: d.minutes }); break;
        case 'loadtest.finished': service(d.service).loadTests.push({ at, ok: d.ok, peak: d.peak }); break;
        case 'slo.sample': service(d.service).samples.push({ t: at, good: d.good, total: d.total }); break;
        case 'work.updated': {
          const w = work(d.key);
          for (const k of ['title', 'type', 'status', 'service', 'criteria', 'assignee']) if (d[k] !== undefined) w[k] = d[k];
          if (!w.service) { const v = Object.values(s.services).find(x => x.config && w.key.startsWith(x.config.jira + '-')); if (v) w.service = v.name; }
          w.createdAt ||= at; w.movedAt = at; break;
        }
        case 'design.reviewed': { const w = work(d.key); w.design = { at, ok: d.ok, by: d.by, note: d.note }; w.movedAt = at; break; }
        case 'change.updated': {
          const c = change(d);
          for (const k of ['number', 'title', 'author', 'agent', 'size', 'migration', 'rules', 'service', 'opener']) if (d[k] !== undefined) c[k] = d[k];
          c.openedAt ||= at;
          c.firstCommitAt ||= d.firstCommitAt || at;
          if (d.sha && d.sha !== c.head) { c.head = d.sha; }
          linkWork(c, d.key || keyIn(d.title));
          claimSha(c, d.sha); break;
        }
        case 'change.reviewed': { const c = change(d); c.approvals = c.approvals.filter(a => a.by !== d.by); if (d.approved) c.approvals.push({ by: d.by, agent: !!d.agent, sha: d.sha, at }); break; }
        case 'change.merged': { const c = change(d); c.mergedAt = at; c.mergeSha = d.sha; claimSha(c, d.sha); break; }
        case 'check.finished': { const c = forSha(e); if (c) c.checks[d.check] = { ok: d.ok, sha: d.sha || c.head, at, detail: d.detail }; break; }
        case 'artifact.published': { const c = forSha(e); if (c) c.artifact = { digest: d.digest, signed: !!d.signed, sbom: !!d.sbom, sha: d.sha || c.mergeSha, at }; break; }
        case 'release.approved': { const c = change(d); c.releaseApprovals = c.releaseApprovals.filter(a => a.by !== d.by); c.releaseApprovals.push({ by: d.by, role: d.role, sha: c.mergeSha, at }); break; }
        case 'deploy.updated': {
          const c = forSha(e); if (!c) break;
          const x = (s.deploys[d.id] ||= { id: d.id, change: c.id, service: c.service, env: d.env, requestedAt: at, startedAt: null, finishedAt: null, state: 'requested', step: 0, unplanned: false, digest: null });
          for (const k of ['step', 'unplanned', 'digest', 'burn', 'sha']) if (d[k] !== undefined) x[k] = d[k];
          x.state = d.state; x.service ||= c.service;
          if (d.state !== 'requested') x.startedAt ||= at;
          if (['succeeded', 'failed', 'rolled-back'].includes(d.state)) x.finishedAt = at;
          if (!c.deploys.includes(x.id)) c.deploys.push(x.id);
          break;
        }
        case 'incident.updated': {
          const i = (s.incidents[d.id] ||= { id: d.id, service: d.service, severity: 3, title: d.id, openedAt: at, resolvedAt: null, change: null, reviewedAt: null });
          for (const k of ['service', 'severity', 'title', 'change', 'source']) if (d[k] !== undefined) i[k] = d[k];
          if (d.state === 'resolved') i.resolvedAt = at;
          if (d.state === 'open') i.resolvedAt = null;
          if (d.reviewed) { i.reviewedAt = at; i.lesson = d.lesson; }
          break;
        }
        case 'action.updated': {
          const a = (s.actions[d.id] ||= { id: d.id, service: d.service, incident: d.incident, title: d.id, owner: null, due: null, openedAt: at, closedAt: null });
          for (const k of ['service', 'incident', 'title', 'owner', 'due']) if (d[k] !== undefined) a[k] = d[k];
          if (d.state === 'closed') a.closedAt = at;
          break;
        }
        case 'waiver.granted': s.waivers.push({ change: d.change, check: d.check, by: d.by, role: d.role, reason: d.reason, expires: d.expires, at }); break;
      }
    };
    [...events].map((e, i) => [e, i]).sort((a, b) => a[0].time - b[0].time || a[1] - b[1]).forEach(([e]) => {
      if (seen.has(e.id)) return;
      seen.add(e.id); s.events.push(e); apply(e);
    });
    s.orphans = Object.values(waiting).flat().length;
    for (const c of Object.values(s.changes)) if (c.work && !s.work[c.work].service) s.work[c.work].service = c.service;
    return s;
  }

  /* ---------- reliability ---------- */
  function budget(svc, now, days = WINDOW_DAYS) {
    const target = (svc.config?.slo.availability ?? 99.5) / 100;
    let good = 0, total = 0;
    for (const x of svc.samples) if (x.t > now - days * DAY && x.t <= now) { good += x.good; total += x.total; }
    if (!total) return { target, known: false, left: 1, sli: null, bad: 0, allowed: 0 };
    const allowed = (1 - target) * total, bad = total - good;
    return { target, known: true, sli: good / total, bad, allowed, left: 1 - bad / allowed };
  }
  function burnRate(svc, now, hours) {
    const target = (svc.config?.slo.availability ?? 99.5) / 100;
    let good = 0, total = 0;
    for (const x of svc.samples) if (x.t > now - hours * HOUR && x.t <= now) { good += x.good; total += x.total; }
    return total ? (1 - good / total) / (1 - target) : 0;
  }
  function budgetSeries(svc, now, days = WINDOW_DAYS) {
    const out = [];
    let total = 0;
    const from = now - days * DAY;
    const inWin = svc.samples.filter(x => x.t > from && x.t <= now);
    for (const x of inWin) total += x.total;
    const allowed = (1 - budget(svc, now, days).target) * total;
    let bad = 0, i = 0;
    for (let d = 0; d <= days; d++) {
      const t = from + d * DAY;
      while (i < inWin.length && inWin[i].t <= t) { bad += inWin[i].total - inWin[i].good; i++; }
      out.push({ t, left: allowed ? 1 - bad / allowed : 1 });
    }
    return out;
  }
  function releaseMode(svc, now) {
    const b = budget(svc, now);
    if (!b.known) return { mode: 'open', label: 'Open', why: 'No reliability data yet' };
    if (b.left <= 0) return { mode: 'shut', label: 'Fixes only', why: 'The error budget is spent' };
    if (b.left < POLICY.carefulBelow) return { mode: 'careful', label: 'Careful', why: `${pct(b.left)} of the error budget is left` };
    return { mode: 'open', label: 'Open', why: `${pct(b.left)} of the error budget is left` };
  }

  const within = (at, days, now) => at && now - at <= days * DAY;
  const lastOk = list => list.filter(x => x.ok).map(x => x.at).sort((a, b) => b - a)[0] || null;
  // The newest drill decides: a failure is not hidden by an earlier pass.
  const drillState = (svc, days, now) => {
    const d = [...(svc?.drills || [])].sort((a, b) => b.at - a.at)[0];
    if (!d) return { ok: false, why: 'No rollback drill on record' };
    if (!d.ok) return { ok: false, why: `The latest rollback drill failed ${ago(d.at, now)}` };
    return { ok: !!within(d.at, days, now), why: `Last drill passed ${ago(d.at, now)}; limit is ${days} days` };
  };
  const pct = x => `${Math.round(x * 100)}%`;
  const ago = (at, now) => { const d = Math.floor((now - at) / DAY); return d <= 0 ? 'today' : d === 1 ? 'yesterday' : `${d} days ago`; };

  function readiness(svc, now) {
    const c = svc.config, t = TIERS[c?.tier || 3], drill = drillState(svc, t.drillDays, now), load = lastOk(svc.loadTests);
    const list = [
      ['Owner and on-call route', !!c, c ? `${c.owner}, paged through ${c.oncall}` : 'Not registered', 'Add factory.yaml'],
      ['Service level objective', !!c, c ? `${c.kind === 'process' ? `${c.slo.availability}% good, by ${c.slo.good}` : `${c.slo.availability}% available, ${c.slo.latencyTarget}% under ${c.slo.latencyMs} ms`}` : 'None', 'Add factory.yaml'],
      ['Alerts, dashboard and rollout files', !!svc.packAt, svc.packAt ? `Installed ${ago(svc.packAt, now)}` : 'Generated but not merged', 'Merge the starter pull request'],
      ['Telemetry arriving', svc.samples.some(x => x.t > now - DAY), svc.samples.length ? 'Receiving samples' : 'No samples in the last day', 'Check the collector setting in the starter files'],
      ['Runbook reviewed', !!within(svc.runbookAt, 180, now), svc.runbookAt ? `Reviewed ${ago(svc.runbookAt, now)}` : 'Generated, not yet reviewed', 'Read and confirm the runbook'],
      ['Rollback drill', drill.ok, drill.why, 'Run a rollback drill'],
      ['Load test', !!within(load, t.loadDays, now), load ? `Last passed ${ago(load, now)}` : 'Never run', 'Run the load test job'],
    ].map(([name, ok, why, fix]) => ({ name, ok, why, fix }));
    return { list, score: list.filter(x => x.ok).length / list.length };
  }

  /* ---------- gates ---------- */
  const isAgent = by => /\[bot\]$|^agent[-:]/.test(by || '');
  function overdueActions(state, name, now) {
    return Object.values(state.actions).filter(a => a.service === name && !a.closedAt && a.due && a.due < now && (state.incidents[a.incident]?.severity ?? 3) <= 2);
  }
  function risk(state, c, now) {
    const svc = state.services[c.service], tier = svc?.config?.tier || 3, f = [];
    f.push([`Tier ${tier} service`, { 1: 30, 2: 15, 3: 5 }[tier]]);
    if (c.size >= 1000) f.push([`${c.size} lines changed`, 30]); else if (c.size >= POLICY.largeChange) f.push([`${c.size} lines changed`, 20]); else if (c.size >= 100) f.push([`${c.size} lines changed`, 10]);
    if (c.migration) f.push(['Changes a database schema', 15]);
    if (c.rules) f.push(['Changes the factory\'s own rules or pipeline', 25]);
    if (c.agent) f.push(['Written by an AI agent', 10]);
    const m = svc && releaseMode(svc, now).mode;
    if (m === 'careful') f.push(['Error budget is low', 15]);
    if (m === 'shut') f.push(['Error budget is spent', 25]);
    const d = metrics(state, now, { service: c.service });
    if (d.deploys >= 4 && d.failRate > 0.2) f.push([`${pct(d.failRate)} of recent releases failed`, 10]);
    const score = Math.min(100, f.reduce((a, x) => a + x[1], 0));
    return { score, factors: f, route: score >= POLICY.sreFrom ? 'sre' : score >= POLICY.autoBelow ? 'team' : 'auto' };
  }
  const ROUTES = { auto: 'Pre-approved', team: 'The service owner approves', sre: 'An SRE approves' };

  function gates(state, c, now) {
    const svc = state.services[c.service], cfg = svc?.config, t = TIERS[cfg?.tier || 3], w = c.work && state.work[c.work];
    const out = { design: [], merge: [], release: [], operate: [] };
    const add = (gate, id, name, status, why, fix) => {
      const wv = state.waivers.find(x => x.change === c.id && x.check === id && x.expires > now);
      if (wv && status === 'fail') { status = 'waived'; why = `${why}. Waived by ${wv.by}: ${wv.reason}`; }
      out[gate].push({ id, gate, name, status, why, fix, canWaive: !POLICY.neverWaive.includes(id) });
    };
    // Design
    add('design', 'D1', 'Work item states what "done" means', w ? (w.criteria ? 'pass' : 'fail') : 'fail', w ? (w.criteria ? `${w.key} has acceptance criteria` : `${w.key} has no acceptance criteria`) : 'No work item is linked', 'Add acceptance criteria to the ticket');
    add('design', 'D2', 'Service has an owner, tier and objective', cfg ? 'pass' : 'fail', cfg ? `${cfg.owner}, tier ${cfg.tier}, ${cfg.slo.availability}%` : 'This repository has no factory.yaml', 'Add factory.yaml');
    const needsDesign = t.designReview && (c.size >= POLICY.largeChange || c.migration);
    add('design', 'D3', 'Failure modes reviewed', !needsDesign ? 'skip' : w?.design ? (w.design.ok ? 'pass' : 'fail') : 'wait', !needsDesign ? 'Only for large or schema changes on tier 1 and 2' : w?.design ? `${w.design.by}: ${w.design.note || (w.design.ok ? 'accepted' : 'changes requested')}` : 'Waiting for a design review', 'Ask for a failure-mode review');
    // Merge
    const human = c.approvals.filter(a => a.by !== c.author && !a.agent && !isAgent(a.by) && a.sha === c.head);
    const stale = c.approvals.some(a => a.sha !== c.head);
    add('merge', 'M1', 'Reviewed by someone other than the author', human.length >= t.approvals ? 'pass' : c.mergedAt ? 'fail' : 'wait', `${human.length} of ${t.approvals} human approvals on the latest commit${stale ? '; an earlier approval no longer counts' : ''}`, 'Ask a colleague to review the latest commit');
    const chk = (id, name, key, fix) => { const k = c.checks[key], cur = k && (k.sha === c.head || k.sha === c.mergeSha); add('merge', id, name, !cur ? 'wait' : k.ok ? 'pass' : 'fail', !cur ? 'No result for the latest commit' : k.detail || (k.ok ? 'Passed' : 'Failed'), fix); };
    chk('M2', 'Tests pass on the latest commit', 'test', 'Fix the failing tests');
    chk('M3', 'No critical security findings', 'scan', 'Fix or replace the affected dependency');
    add('merge', 'M4', 'Traceable to a work item', c.work ? 'pass' : 'fail', c.work ? `Linked to ${c.work}` : 'No ticket key in the title or branch', 'Put the ticket key in the title');
    // Release
    const a = c.artifact, right = a && a.sha === c.mergeSha;
    add('release', 'R1', 'Signed build from the merged commit', !c.mergedAt || !a ? 'wait' : right && a.signed && a.sbom ? 'pass' : 'fail', !a ? 'No build yet' : !right ? 'The build came from a different commit' : !a.signed ? 'The build is not signed' : !a.sbom ? 'The build has no component list' : `Digest ${a.digest.slice(0, 19)}`, 'Build with the factory pipeline');
    const dep = c.deploys.map(id => state.deploys[id]), stage = dep.filter(d => d.env === 'staging').sort((x, y) => y.requestedAt - x.requestedAt)[0];
    const same = stage && a && (stage.digest ? stage.digest === a.digest : stage.sha === a.sha);
    add('release', 'R2', 'Same build proven in staging', !stage ? 'wait' : stage.state === 'succeeded' && same ? 'pass' : stage.state === 'succeeded' ? (a ? 'fail' : 'wait') : ['failed', 'rolled-back'].includes(stage.state) ? 'fail' : 'wait', !stage ? 'Not deployed to staging' : stage.state === 'succeeded' ? (same ? 'Passed in staging' : a ? 'Staging ran a different build' : 'Passed before the merge; the release build runs again') : `Staging is ${stage.state}`, 'Deploy this build to staging');
    const mode = svc ? releaseMode(svc, now) : { mode: 'open', why: 'No reliability data yet' }, feature = POLICY.featureTypes.includes(w?.type || 'task');
    add('release', 'R3', 'Error budget allows this change', mode.mode === 'shut' ? (feature ? 'fail' : 'pass') : mode.mode === 'careful' ? 'warn' : 'pass', mode.mode === 'shut' && !feature ? 'Budget is spent; fixes may still ship' : mode.why, 'Ship reliability work first, or wait for the budget to recover');
    const drill = drillState(svc, t.drillDays, now);
    add('release', 'R4', 'Rollback proven recently', drill.ok ? 'pass' : t === TIERS[3] ? 'warn' : 'fail', drill.why, 'Run a rollback drill');
    add('release', 'R5', 'Alerts, dashboard and runbook in place', svc?.packAt ? 'pass' : t === TIERS[3] ? 'warn' : 'fail', svc?.packAt ? 'Installed from the factory files' : 'The starter pull request is not merged', 'Merge the starter pull request');
    const od = overdueActions(state, c.service, now);
    add('release', 'R6', 'No overdue incident actions', !od.length ? 'pass' : feature && t !== TIERS[3] ? 'fail' : 'warn', od.length ? `${od.length} overdue: ${od[0].title}` : 'None overdue', 'Close the action or agree a new date with SRE');
    const live = Object.values(state.incidents).filter(i => !i.resolvedAt && i.severity <= 2 && (i.service === c.service || cfg?.dependsOn.includes(i.service)));
    add('release', 'R7', 'No live major incident here or upstream', live.length ? (feature ? 'fail' : 'warn') : 'pass', live.length ? `${live[0].id} is open on ${live[0].service}` : 'None open', 'Wait until the incident is resolved');
    const win = windowState(cfg?.changeWindow || 'any', now);
    add('release', 'R8', 'Inside the change window', win.open ? 'pass' : 'wait', win.why, 'It will continue when the window opens');
    const r = risk(state, c, now), okBy = c.releaseApprovals.filter(x => x.by !== c.author && x.sha === c.mergeSha && !isAgent(x.by) && (r.route === 'sre' ? x.role === 'sre' : true));
    add('release', 'R9', 'Approval matches the risk', r.route === 'auto' || okBy.length ? 'pass' : 'wait', `Risk ${r.score}: ${ROUTES[r.route][0].toLowerCase() + ROUTES[r.route].slice(1)}${okBy.length ? ` (${okBy[0].by})` : r.route === 'auto' ? '' : ', not yet given'}`, r.route === 'sre' ? 'Ask an SRE' : 'Ask the service owner');
    // Operate
    const prod = dep.filter(d => d.env === 'production').sort((x, y) => y.requestedAt - x.requestedAt)[0];
    add('operate', 'O1', 'Canary stays inside the error budget', !prod || prod.state === 'requested' ? 'wait' : ['failed', 'rolled-back'].includes(prod.state) ? 'fail' : prod.state === 'succeeded' ? 'pass' : (prod.burn || 0) >= 14.4 ? 'fail' : 'wait', !prod ? 'Not in production' : prod.state === 'rolled-back' ? `Rolled back at ${prod.step}%: burn rate ${prod.burn ?? 'high'}` : prod.state === 'succeeded' ? 'Reached 100% of traffic' : prod.state === 'running' ? `At ${prod.step}% of traffic` : `Deploy is ${prod.state}`, 'Fix the cause, then release again');
    const status = {};
    for (const g of Object.keys(out)) status[g] = out[g].some(x => x.status === 'fail') ? 'fail' : out[g].some(x => x.status === 'wait') ? 'wait' : 'pass';
    const current = prod?.state === 'succeeded' ? null : prod && ['running', 'failed', 'rolled-back'].includes(prod.state) ? 'operate' : c.mergedAt ? 'release' : status.design === 'fail' ? 'design' : 'merge';
    return { checks: out, status, current, risk: r, prod, staging: stage };
  }
  /* One answer for the deploy job: go, hold (a person or a clock must act) or stop. */
  function decide(state, c, now) {
    const g = gates(state, c, now), all = [...g.checks.design, ...g.checks.merge, ...g.checks.release];
    const stop = all.filter(x => x.status === 'fail'), hold = all.filter(x => x.status === 'wait');
    return { decision: stop.length ? 'stop' : hold.length ? 'hold' : 'go', stop, hold, risk: g.risk };
  }

  /* Stage comes from evidence, never from the ticket's own status. */
  function locate(state, w, now) {
    const cs = w.changes.map(id => state.changes[id]).sort((a, b) => (b.openedAt || 0) - (a.openedAt || 0)), c = cs[0];
    const ids = new Set(w.changes), inc = Object.values(state.incidents).filter(i => ids.has(i.change));
    const openLearning = inc.some(i => i.resolvedAt && (!i.reviewedAt || Object.values(state.actions).some(a => a.incident === i.id && !a.closedAt)));
    const g = c && gates(state, c, now), prod = g?.prod;
    let stage, flag = 'moving', need = '';
    if (!c) { stage = w.design ? 'design' : /design|review/i.test(w.status) ? 'design' : 'plan'; need = stage === 'plan' ? 'Not started' : 'In design'; }
    else if (prod?.state === 'succeeded') stage = openLearning ? 'learn' : 'operate';
    else if (openLearning && prod?.state === 'rolled-back') stage = 'learn';
    else if (prod) stage = prod.state === 'requested' ? 'release' : 'operate';
    else if (c.mergedAt) stage = g.checks.release.slice(0, 2).every(x => x.status === 'pass') ? 'release' : 'verify';
    else stage = 'build';
    if (g?.current) {
      const list = g.current === 'merge' ? [...g.checks.design, ...g.checks.merge] : g.current === 'release' ? [...g.checks.design, ...g.checks.merge, ...g.checks.release] : g.checks[g.current];
      const f = list.find(x => x.status === 'fail'), h = list.find(x => x.status === 'wait');
      if (f) { flag = 'stopped'; need = f.fix; } else if (h) { flag = ['M1', 'R9', 'D3'].includes(h.id) ? 'person' : 'moving'; need = h.why; }
    }
    if (stage === 'learn') { flag = 'person'; need = 'Finish the incident review and its actions'; }
    const last = Math.max(w.movedAt || 0, ...cs.flatMap(x => [x.openedAt || 0, x.mergedAt || 0, x.artifact?.at || 0, ...x.approvals.map(a => a.at), ...x.deploys.map(d => state.deploys[d].finishedAt || state.deploys[d].requestedAt)]));
    const done = stage === 'operate' && prod?.state === 'succeeded';
    let drift = null;
    if (/^(done|closed|resolved)$/i.test(w.status) && !done && stage !== 'learn') drift = `The ticket says ${w.status}, but this is not in production`;
    else if (/^(to do|open|backlog)$/i.test(w.status) && c) drift = `The ticket says ${w.status}, but code is already in progress`;
    return { stage, flag, need, change: c || null, gate: g, last, done, drift, idleDays: Math.floor((now - last) / DAY) };
  }

  /* ---------- delivery measures (the five DORA metrics) ---------- */
  function median(a) { if (!a.length) return null; const b = [...a].sort((x, y) => x - y), m = b.length >> 1; return b.length % 2 ? b[m] : (b[m - 1] + b[m]) / 2; }
  function metrics(state, now, { service = null, days = WINDOW_DAYS } = {}) {
    const from = now - days * DAY;
    const prod = Object.values(state.deploys).filter(d => d.env === 'production' && d.finishedAt > from && d.finishedAt <= now && (!service || d.service === service));
    const ok = prod.filter(d => d.state === 'succeeded');
    const incidents = Object.values(state.incidents);
    const bad = prod.filter(d => d.state !== 'succeeded' || incidents.some(i => i.change === d.change));
    const recover = bad.map(d => { const i = incidents.find(x => x.change === d.change); return i?.resolvedAt ? i.resolvedAt - i.openedAt : null; }).filter(x => x !== null);
    return {
      deploys: prod.length, perWeek: ok.length / (days / 7),
      leadTime: median(ok.map(d => d.finishedAt - state.changes[d.change].firstCommitAt).filter(x => x > 0)),
      failRate: prod.length ? bad.length / prod.length : 0, recovery: median(recover),
      reworkRate: prod.length ? prod.filter(d => d.unplanned).length / prod.length : 0,
    };
  }

  /* ---------- the built-in SRE principal: rules that turn state into ranked advice ---------- */
  function principal(state, now) {
    const out = [], say = (rank, service, title, why, act, link) => out.push({ rank, service, title, why, act, link });
    for (const svc of Object.values(state.services)) {
      if (!svc.config) continue;
      const n = svc.name, m = releaseMode(svc, now), b = budget(svc, now), fast = burnRate(svc, now, 1), t = TIERS[svc.config.tier];
      if (fast >= 14.4) say(1, n, `${n} is burning its budget ${Math.round(fast)} times too fast`, 'At this rate a 30-day budget lasts about two days or less', 'Roll back the last change now', 'service');
      if (m.mode === 'shut') say(2, n, `${n} has spent its error budget`, `${(b.sli * 100).toFixed(3)}% good against a ${svc.config.slo.availability}% objective over 28 days`, 'Ship fixes only until the budget recovers', 'service');
      else if (m.mode === 'careful') say(5, n, `${n} is close to its limit`, m.why, 'Keep changes small and slow the canary', 'service');
      const drill = drillState(svc, t.drillDays, now);
      if (svc.config.tier < 3 && !drill.ok) say(3, n, `${n} has not proven it can roll back`, drill.why, 'Run a rollback drill', 'drill');
      const od = overdueActions(state, n, now);
      if (od.length) say(4, n, `${n} has ${od.length === 1 ? 'an overdue incident action' : `${od.length} overdue incident actions`}`, `${od[0].title}, due ${ago(od[0].due, now)}`, 'Close it before shipping features', 'action:' + od[0].id);
      const d = metrics(state, now, { service: n });
      if (d.deploys >= 4 && d.failRate > 0.2) say(6, n, `${pct(d.failRate)} of ${n} releases failed this month`, `${d.deploys} releases in 28 days`, 'Cut change size and add a test for each failure', 'service');
    }
    for (const w of Object.values(state.work)) {
      const l = locate(state, w, now);
      if (l.drift) say(7, w.service, `${w.key} is not where Jira says it is`, l.drift, 'Correct the ticket or finish the release', 'work:' + w.key);
      else if (!l.done && l.stage !== 'learn' && l.change && l.idleDays >= POLICY.stuckDays) say(8, w.service, `${w.key} has not moved for ${l.idleDays} days`, l.need || 'No new evidence', 'Finish it, split it or drop it', 'work:' + w.key);
    }
    for (const i of Object.values(state.incidents)) if (i.resolvedAt && !i.reviewedAt && i.severity <= 2 && now - i.resolvedAt > 3 * DAY) say(4, i.service, `${i.id} still needs its review`, `Resolved ${ago(i.resolvedAt, now)}`, 'Write the review while people remember it', 'service');
    return out.sort((a, b) => a.rank - b.rank || (a.service || '').localeCompare(b.service || ''));
  }

  const PIN = {
    checkout: 'actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1', upload: 'actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9 # v7.0.2',
    download: 'actions/download-artifact@9000827ccba6bdab643e8b6fd33ac0654aef8333 # v8.0.2', provenance: 'actions/attest-build-provenance@4d101475d8b20a2381f78447822ac1eab6504dd8 # v4.2.2',
    sbom: 'actions/attest-sbom@c604332985a26aa8cf1bdc465b92731239ec6b9e # v4.1.0',
  };
  const runbookUrl = c => `https://github.com/${c.repo}/blob/main/ops/runbook.md`;
  const calm = c => {
    const s = c.service, node = (id, d) => ({ 'unique-id': id, 'node-type': 'service', name: id, description: d });
    return JSON.stringify({
      $schema: 'https://calm.finos.org/release/1.2/meta/calm.json',
      nodes: [node(s, `Tier ${c.tier} service owned by ${c.owner}`), ...c.dependsOn.map(d => node(d, `Upstream dependency of ${s}`))],
      relationships: c.dependsOn.map(d => ({ 'unique-id': `${s}-to-${d}`, description: `${s} calls ${d}`, 'relationship-type': { connects: { source: { node: s }, destination: { node: d } } } })),
    }, null, 2) + '\n';
  };
  const dashboard = (c, panels) => JSON.stringify({
    title: `${c.service} service level`, uid: `factory-${c.service}`.slice(0, 40), schemaVersion: 39, tags: ['factory', `tier-${c.tier}`], time: { from: 'now-6h', to: 'now' },
    templating: { list: [{ name: 'datasource', type: 'datasource', query: 'prometheus' }] },
    panels: panels.map(([title, expr, unit], i) => ({ id: i + 1, title, type: 'timeseries', datasource: { type: 'prometheus', uid: '${datasource}' }, gridPos: { h: 8, w: 12, x: i % 2 * 12, y: (i >> 1) * 8 }, fieldConfig: { defaults: { unit }, overrides: [] }, targets: [{ refId: 'A', expr }] })),
  }, null, 2) + '\n';

  /* A service that is not a web server: a trading engine, a batch job, a feed handler.
     It names two counters, good and total; the pipeline builds, proves and releases a package. */
  function processPack(c) {
    const s = c.service, err = +(1 - c.slo.availability / 100).toFixed(6), sel = `{service="${s}"}`, files = {};
    const ratio = w => `1 - sum(increase(${c.slo.good}${sel}[${w}])) / (sum(increase(${c.slo.total}${sel}[${w}])) > 0)`;
    const alert = (name, burn, long, short, sev, text) => `      - alert: ${name}
        expr: factory:error_ratio:rate${long}${sel} > ${+(burn * err).toFixed(6)} and factory:error_ratio:rate${short}${sel} > ${+(burn * err).toFixed(6)}
        for: 2m
        labels: { service: ${s}, severity: ${sev}, route: "${c.oncall}" }
        annotations: { summary: "${s}: ${text}", runbook: "${runbookUrl(c)}" }`;
    files['observability/slo-rules.yaml'] = `# Generated by the factory from factory.yaml. Change the objective there, not here.
groups:
  - name: ${s}-slo-records
    interval: 30s
    rules:
${['5m', '30m', '1h', '6h', '3d'].map(w => `      - record: factory:error_ratio:rate${w}\n        expr: ${ratio(w)}\n        labels: { service: ${s} }`).join('\n')}
  - name: ${s}-slo-alerts
    rules:
${alert('BudgetFastBurn', 14.4, '1h', '5m', 'page', 'using 2% of the 30-day budget per hour')}
${alert('BudgetSlowBurn', 6, '6h', '30m', 'page', 'using 5% of the 30-day budget per 6 hours')}
${alert('BudgetLeak', 1, '3d', '6h', 'ticket', 'on course to spend the whole budget')}
      - alert: TelemetryStopped
        expr: absent(${c.slo.total}${sel}) or changes(${c.slo.total}${sel}[10m]) == 0
        for: 5m
        labels: { service: ${s}, severity: ticket, route: "${c.oncall}" }
        annotations: { summary: "${s}: no new telemetry; expected only when no session is running", runbook: "${runbookUrl(c)}" }
`;
    files['observability/dashboard.json'] = dashboard(c, [
      ['Error budget burn rate, 1 hour', `factory:error_ratio:rate1h${sel} / ${err}`, 'none'], ['Good share, 5 minutes', `1 - factory:error_ratio:rate5m${sel}`, 'percentunit'],
    ]);
    const dl = `      - uses: ${PIN.download}\n        with: { name: package, path: dist }`;
    files['.github/workflows/factory.yml'] = `# Generated by the factory. Your commands live in the Makefile: test, scan, package, staging, drill, release.
name: factory
on:
  pull_request:
  push: { branches: [main] }
permissions: { contents: read }
concurrency:
  group: factory-\${{ github.event.pull_request.number || github.sha }}
  cancel-in-progress: \${{ github.event_name == 'pull_request' }}
env:
  SHA: \${{ github.event.pull_request.head.sha || github.sha }}
  SIGN: \${{ github.event_name == 'push' || github.event.pull_request.head.repo.full_name == github.repository }}
jobs:
  test:
    runs-on: ubuntu-latest
    timeout-minutes: 20
    steps:
      - uses: ${PIN.checkout}
      - run: make test
  scan:
    runs-on: ubuntu-latest
    timeout-minutes: 20
    steps:
      - uses: ${PIN.checkout}
      - run: make scan
  build:
    runs-on: ubuntu-latest
    timeout-minutes: 20
    permissions: { contents: read, id-token: write, attestations: write }
    steps:
      - uses: ${PIN.checkout}
      - run: make package   # writes dist/${s}.tar.gz and dist/sbom.spdx.json
      - if: env.SIGN == 'true'
        uses: ${PIN.provenance}
        with: { subject-path: dist/${s}.tar.gz }
      - if: env.SIGN == 'true'
        uses: ${PIN.sbom}
        with: { subject-path: dist/${s}.tar.gz, sbom-path: dist/sbom.spdx.json }
      - uses: ${PIN.upload}
        with: { name: package, path: dist, if-no-files-found: error }
  staging:
    needs: build
    runs-on: ubuntu-latest
    timeout-minutes: 20
    steps:
      - uses: ${PIN.checkout}
${dl}
      - run: make staging   # runs the package itself, not a rebuild
  drill:
    needs: build
    runs-on: ubuntu-latest
    timeout-minutes: 20
    steps:
      - uses: ${PIN.checkout}
        with: { fetch-depth: 0 }
${dl}
      - run: make drill     # proves the previous version can take over
  gate:
    needs: [test, scan, build, staging, drill]
    if: always() && !cancelled()
    runs-on: ubuntu-latest
    timeout-minutes: 10
    permissions: { contents: read, pull-requests: read, issues: read, checks: read, deployments: read, attestations: read }
    env: { GH_TOKEN: "\${{ github.token }}" }
    steps:
      - uses: ${PIN.checkout}
      - if: needs.build.result == 'success'
        uses: ${PIN.download}
        with: { name: package, path: dist }
      - name: Check the build's signature
        if: env.SIGN == 'true' && needs.build.result == 'success'
        run: |
          gh attestation verify dist/${s}.tar.gz --repo "$GITHUB_REPOSITORY" --source-ref "$GITHUB_REF" --source-digest "$GITHUB_SHA" --signer-workflow "$GITHUB_REPOSITORY/.github/workflows/factory.yml"
          touch dist/verified
      - name: Decide
        run: node .factory/cli.js check --sha "$SHA" --package dist/${s}.tar.gz
  production:
    if: github.ref == 'refs/heads/main' && needs.gate.result == 'success'
    needs: [gate]
    runs-on: ubuntu-latest
    timeout-minutes: 10
    environment: production
    permissions: { contents: write }
    env: { GH_TOKEN: "\${{ github.token }}" }
    steps:
      - uses: ${PIN.checkout}
${dl}
      - run: make release
`;
    files['ops/runbook.md'] = `# ${s} runbook

Owner: ${c.owner}. Paged through ${c.oncall}. Tier ${c.tier}.

## Objective

${c.slo.availability}% good over 28 days, measured as \`${c.slo.good} / ${c.slo.total}\`.

## First five minutes

1. Did a new version go out? The releases page lists each one with its checks.
2. If it did, go back first and find the cause later: start the previous release's package.
3. Check upstream services: ${c.dependsOn.length ? c.dependsOn.join(', ') : 'none declared'}.

## Alerts

| Alert | Meaning | First action |
|---|---|---|
| BudgetFastBurn | 2% of the monthly budget is going each hour | Stop, go back a version |
| BudgetSlowBurn | 5% of the monthly budget is going each 6 hours | Investigate now |
| BudgetLeak | The budget will run out this month | Fix in working hours |
| TelemetryStopped | No new measurements | Check the process, then the metrics file |

## Team notes

Add what only your team knows: safe restarts, kill switches, who to call.
`;
    files['architecture/calm.json'] = calm(c);
    return files;
  }

  /* ---------- generated files: what a team gets for five lines of config ---------- */
  function starterPack(c) {
    if (c.kind === 'process') return processPack(c);
    const s = c.service, U = s.replace(/-/g, '_'), t = TIERS[c.tier], err = +(1 - c.slo.availability / 100).toFixed(6), lerr = +(1 - c.slo.latencyTarget / 100).toFixed(6), le = c.slo.latencyMs / 1000;
    const M = 'http_server_request_duration_seconds', bad = w => `sum(rate(${M}_count{job="${s}",http_response_status_code=~"5.."}[${w}]))`, all = w => `sum(rate(${M}_count{job="${s}"}[${w}]))`;
    const wins = ['5m', '30m', '1h', '6h', '3d'];
    const rec = wins.map(w => `      - record: factory:error_ratio:rate${w}
        expr: (${bad(w)} or vector(0)) / ${all(w)}
        labels: { service: ${s} }
      - record: factory:slow_ratio:rate${w}
        expr: 1 - sum(rate(${M}_bucket{job="${s}",le="${le}"}[${w}])) / ${all(w)}
        labels: { service: ${s} }`).join('\n');
    const alert = (name, metric, budgetErr, burn, long, short, sev, text) => `      - alert: ${name}
        expr: factory:${metric}:rate${long}{service="${s}"} > ${+(burn * budgetErr).toFixed(6)} and factory:${metric}:rate${short}{service="${s}"} > ${+(burn * budgetErr).toFixed(6)}
        for: 2m
        labels: { service: ${s}, severity: ${sev}, route: "${c.oncall}" }
        annotations:
          summary: "${s}: ${text}"
          runbook: "https://github.com/${c.repo}/blob/main/ops/runbook.md"`;
    const files = {};
    files['observability/slo-rules.yaml'] = `# Generated by the factory from factory.yaml. Change the objective there, not here.
groups:
  - name: ${s}-slo-records
    interval: 30s
    rules:
${rec}
  - name: ${s}-slo-alerts
    rules:
${[['Errors', 'error_ratio', err, 'errors'], ['Slow', 'slow_ratio', lerr, 'slow requests']].map(([n, m, e, x]) => [
      alert(`${n}BudgetFastBurn`, m, e, 14.4, '1h', '5m', 'page', `${x} are using 2% of the 30-day budget per hour`),
      alert(`${n}BudgetSlowBurn`, m, e, 6, '6h', '30m', 'page', `${x} are using 5% of the 30-day budget per 6 hours`),
      alert(`${n}BudgetLeak`, m, e, 1, '3d', '6h', 'ticket', `${x} are on course to spend the whole budget`)].join('\n')).join('\n')}
  - name: ${s}-telemetry
    rules:
      - alert: TelemetryMissing
        expr: absent(${M}_count{job="${s}"})
        for: 10m
        labels: { service: ${s}, severity: page, route: "${c.oncall}" }
        annotations:
          summary: "${s}: no telemetry for 10 minutes"
          runbook: "https://github.com/${c.repo}/blob/main/ops/runbook.md"
`;
    files['deploy/rollout.yaml'] = `# Generated by the factory. Canary steps come from tier ${c.tier}.
apiVersion: argoproj.io/v1alpha1
kind: Rollout
metadata:
  name: ${s}
spec:
  workloadRef: { apiVersion: apps/v1, kind: Deployment, name: ${s} }
  strategy:
    canary:
      analysis:
        templates: [{ templateName: ${s}-budget }]
      steps:
${t.canary.map(p => `        - setWeight: ${p}\n        - pause: { duration: ${t.bakeMin}m }`).join('\n')}
---
apiVersion: argoproj.io/v1alpha1
kind: AnalysisTemplate
metadata:
  name: ${s}-budget
spec:
  metrics:
    - name: burn-rate
      interval: 1m
      failureLimit: 2
      successCondition: len(result) == 0 || result[0] < 14.4
      provider:
        prometheus:
          address: http://prometheus:9090
          query: factory:error_ratio:rate5m{service="${s}"} / ${err}
`;
    files['.github/workflows/factory.yml'] = `# Generated by the factory. Put your own build commands in the Makefile targets.
name: factory
on:
  pull_request:
  push: { branches: [main] }
permissions: { contents: read }
jobs:
  test:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - run: make test
  scan:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - run: make scan
  build:
    if: github.ref == 'refs/heads/main'
    needs: [test, scan]
    runs-on: ubuntu-latest
    permissions: { contents: read, id-token: write, attestations: write }
    outputs: { digest: "\${{ steps.build.outputs.digest }}" }
    steps:
      - uses: actions/checkout@v4
      - id: build
        run: make image   # must write digest=sha256:... to $GITHUB_OUTPUT
      - uses: actions/attest-build-provenance@v2
        with:
          subject-name: ${s}
          subject-digest: \${{ steps.build.outputs.digest }}
      - run: make sbom    # must write sbom.spdx.json
      - uses: actions/attest-sbom@v2
        with:
          subject-name: ${s}
          subject-digest: \${{ steps.build.outputs.digest }}
          sbom-path: sbom.spdx.json
      - name: Report the signed build
        env: { DIGEST: "\${{ steps.build.outputs.digest }}", TOKEN: "\${{ secrets.FACTORY_TOKEN }}", URL: "\${{ vars.FACTORY_URL }}" }
        run: |
          jq -n --arg id "$GITHUB_RUN_ID-artifact" --arg repo "$GITHUB_REPOSITORY" --arg sha "$GITHUB_SHA" --arg digest "$DIGEST" \\
            '{id:$id,type:"artifact.published",data:{repo:$repo,sha:$sha,digest:$digest,signed:true,sbom:true}}' |
            curl --fail-with-body -sS -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" --data-binary @- "$URL/events"
  staging:
    needs: build
    runs-on: ubuntu-latest
    environment: staging
    steps:
      - uses: actions/checkout@v4
      - run: make deploy ENV=staging DIGEST="$DIGEST"
        env: { DIGEST: "\${{ needs.build.outputs.digest }}" }
  production:
    needs: [build, staging]
    runs-on: ubuntu-latest
    environment: production   # the factory approves or rejects this job
    steps:
      - uses: actions/checkout@v4
      - run: make deploy ENV=production DIGEST="$DIGEST"
        env: { DIGEST: "\${{ needs.build.outputs.digest }}" }
`;
    files['ops/runbook.md'] = `# ${s} runbook

Owner: ${c.owner}. Paged through ${c.oncall}. Tier ${c.tier}.

## Objectives

- ${c.slo.availability}% of requests succeed over 28 days.
- ${c.slo.latencyTarget}% of requests finish within ${c.slo.latencyMs} ms.

## First five minutes

1. Open the factory page for ${s}. Check whether a release happened in the last hour.
2. If it did, roll back first and find the cause later: \`kubectl argo rollouts undo ${s}\`
3. Check upstream services: ${c.dependsOn.length ? c.dependsOn.join(', ') : 'none declared'}.
4. If errors continue 15 minutes after the rollback, page the on-call SRE.

## Alerts

| Alert | Meaning | First action |
|---|---|---|
| ErrorsBudgetFastBurn | 2% of the monthly budget is going each hour | Roll back |
| ErrorsBudgetSlowBurn | 5% of the monthly budget is going each 6 hours | Investigate now |
| ErrorsBudgetLeak | The budget will run out this month | Fix in working hours |
| SlowBudget (same three speeds) | Requests are missing the latency objective | Check saturation, then roll back |
| TelemetryMissing | The factory cannot see this service | Check the collector |

## Team notes

Add what only your team knows: safe restarts, data repair, who to call.
`;
    const node = (id, name, d) => ({ 'unique-id': id, 'node-type': 'service', name, description: d });
    files['architecture/calm.json'] = JSON.stringify({
      $schema: 'https://calm.finos.org/release/1.2/meta/calm.json',
      nodes: [node(s, s, `Tier ${c.tier} service owned by ${c.owner}`), ...c.dependsOn.map(d => node(d, d, `Upstream dependency of ${s}`))],
      relationships: c.dependsOn.map(d => ({ 'unique-id': `${s}-to-${d}`, description: `${s} calls ${d}`, 'relationship-type': { connects: { source: { node: s }, destination: { node: d } } } })),
    }, null, 2) + '\n';
    const panel = (id, title, expr, unit, x, y) => ({ id, title, type: 'timeseries', datasource: { type: 'prometheus', uid: '${datasource}' }, gridPos: { h: 8, w: 12, x, y }, fieldConfig: { defaults: { unit }, overrides: [] }, targets: [{ refId: 'A', expr }] });
    files['observability/dashboard.json'] = JSON.stringify({
      title: `${s} service level`, uid: `factory-${s}`.slice(0, 40), schemaVersion: 39, tags: ['factory', `tier-${c.tier}`], time: { from: 'now-6h', to: 'now' },
      templating: { list: [{ name: 'datasource', type: 'datasource', query: 'prometheus' }] },
      panels: [
        panel(1, 'Error budget burn rate, 1 hour', `factory:error_ratio:rate1h{service="${s}"} / ${err}`, 'none', 0, 0),
        panel(2, 'Requests per second', all('5m'), 'reqps', 12, 0),
        panel(3, 'Failed requests', `factory:error_ratio:rate5m{service="${s}"}`, 'percentunit', 0, 8),
        panel(4, '99th percentile response time', `histogram_quantile(0.99, sum by (le) (rate(${M}_bucket{job="${s}"}[5m])))`, 's', 12, 8),
      ],
    }, null, 2) + '\n';
    return files;
  }

  root.Factory = { HOUR, DAY, WINDOW_DAYS, STAGES, TIERS, POLICY, ROUTES, parseYaml, readConfig, windowState, keyIn, project, budget, burnRate, budgetSeries, releaseMode, readiness, risk, gates, decide, locate, metrics, principal, starterPack, workKey, overdueActions, pct, ago };
})(globalThis);
