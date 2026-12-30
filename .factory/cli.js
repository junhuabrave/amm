#!/usr/bin/env node
/* factory init               write the starter files for this repository
   factory check --sha SHA    decide whether this commit may be released (used by the pipeline)
   factory export             print this repository's record as factory events */
import './core.js';
import { syncRepo } from './sync.js';
import { existsSync, mkdirSync, readFileSync, writeFileSync, appendFileSync, copyFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
const F = globalThis.Factory, HERE = dirname(fileURLToPath(import.meta.url));
const [cmd, ...rest] = process.argv.slice(2), opt = n => { const i = rest.indexOf(`--${n}`); return i < 0 ? null : rest[i + 1]; };
const die = (m, code = 2) => { console.error(m); process.exit(code); };

export function render(cfg, state, change, now, notes, merged) {
  const g = F.gates(state, change, now), v = F.decide(state, change, now), word = { go: 'Go', hold: 'Hold', stop: 'Stop' }[v.decision];
  const mark = { pass: 'Pass', fail: 'STOPPED', wait: 'Waiting', warn: 'Take care', skip: 'Not needed', waived: 'Waived' }, cell = x => String(x).replace(/[|\r\n<>]/g, ' ');
  const show = merged ? ['design', 'merge', 'release'] : ['design', 'merge'], pr = `#${change.number}`;
  const next = [...v.stop, ...v.hold].filter(x => show.includes(x.gate));
  const head = merged ? `${word}: ${next[0] ? next[0].why : 'every check passed'}` : next.length ? `Not ready to merge: ${next[0].why}` : 'Ready to merge';
  const how = [];
  if (next.some(x => x.id === 'M1')) how.push(merged ? 'It was merged without a review that counts. Comment on the pull request, then re-run this job.' : 'A person who did not write the code reviews it: approve on GitHub, or, if the pull request is under your own name, comment:', '', `\`/approve ${change.head.slice(0, 7)}\``);
  if (next.some(x => x.id === 'D3')) how.push('An SRE named in factory.yaml comments `/design-ok` after checking the failure modes.');
  if (next.some(x => x.id === 'R9')) how.push(`Comment \`/release ${change.mergeSha.slice(0, 7)}\` on ${pr}, then re-run this job.`);
  return { decision: v.decision, ready: !next.length, next, text: [`## ${head}`, '', `${cfg.service}, tier ${cfg.tier}. ${pr} ${cell(change.title)}. Written by ${change.author}. Risk ${g.risk.score} of 100: ${F.ROUTES[g.risk.route].toLowerCase()} (${g.risk.factors.map(([n, p]) => `${n} ${p}`).join(', ')}).`, '', ...how, how.length ? '' : null,
    '| Gate | Check | Result | Why |', '|---|---|---|---|', ...show.flatMap(k => g.checks[k].map(x => `| ${k} | ${cell(x.name)} | ${mark[x.status]} | ${cell(x.why)} |`)), '', ...notes.map(n => `Note: ${cell(n)}`)].filter(x => x !== null).join('\n') };
}

async function main() {
  if (!['init', 'check', 'export'].includes(cmd)) die('usage: factory init | check --sha SHA [--package FILE] | export [--since DATE]');
  if (!existsSync('factory.yaml')) die('No factory.yaml here. Five lines are enough:\n\nservice: my-service\nowner: my-team\ntier: 3\nrepo: owner/name\ntickets: github\n\nAdd "kind: process" if it is not a web service.');
  const r = F.readConfig(readFileSync('factory.yaml', 'utf8'));
  if (!r.config) die(`factory.yaml:\n- ${r.errors.join('\n- ')}`);
  const cfg = r.config;

  if (cmd === 'init') {
    for (const [p, text] of Object.entries(F.starterPack(cfg))) {
      if (existsSync(p) && readFileSync(p, 'utf8') !== text && !rest.includes('--force')) { console.log(`kept     ${p} (differs; --force replaces it)`); continue; }
      mkdirSync(dirname(p), { recursive: true }); writeFileSync(p, text); console.log(`wrote    ${p}`);
    }
    if (cfg.kind === 'process' && HERE !== join(process.cwd(), '.factory')) { mkdirSync('.factory', { recursive: true }); for (const f of ['core.js', 'sync.js', 'cli.js']) copyFileSync(join(HERE, f), join('.factory', f)); writeFileSync('.factory/package.json', '{ "type": "module", "private": true }\n'); console.log('wrote    .factory/ (the gate itself, no dependencies)'); }
    const need = cfg.kind === 'process' ? ['test', 'scan', 'package', 'staging', 'drill', 'release'] : ['test', 'scan', 'image', 'sbom', 'deploy'], have = existsSync('Makefile') ? readFileSync('Makefile', 'utf8') : '';
    const missing = need.filter(t => !new RegExp(`^${t}:`, 'm').test(have));
    console.log(missing.length ? `\nNext: add these Makefile targets: ${missing.join(', ')}` : '\nThe Makefile has every target. Commit, push and open a pull request.');
    return;
  }

  const token = process.env.GH_TOKEN || process.env.GITHUB_TOKEN, api = async path => {
    const x = await fetch((process.env.GITHUB_API_URL || 'https://api.github.com') + path, { headers: { accept: 'application/vnd.github+json', 'x-github-api-version': '2022-11-28', ...(token ? { authorization: `Bearer ${token}` } : {}) } });
    if (!x.ok) throw new Error(`GitHub answered ${x.status} for ${path}`);
    return x.json();
  };
  const setup = [{ id: 'cfg', type: 'service.registered', time: 1, source: 'factory.yaml', data: { config: cfg } }];
  if (Object.entries(F.starterPack(cfg)).every(([p]) => existsSync(p))) setup.push({ id: 'pack', type: 'pack.installed', time: 2, source: 'factory.yaml', data: { service: cfg.service } });

  if (cmd === 'export') { const { events, notes } = await syncRepo(cfg, api, { since: Date.parse(opt('since') || 0) || 0 }); notes.forEach(n => console.error(n)); console.log(JSON.stringify([...setup, ...events])); return; }

  const sha = opt('sha') || die('check needs --sha'), linked = await api(`/repos/${cfg.repo}/commits/${sha}/pulls`);
  const pr = linked.find(p => p.merge_commit_sha === sha && p.merged_at) || linked.find(p => p.head.sha === sha) || linked[0];
  if (!pr) die(`Stop: commit ${sha.slice(0, 7)} did not come from a pull request, so nothing is known about it`, 1);
  const { events, notes } = await syncRepo(cfg, api, { pulls: [pr.number] }), merged = !!pr.merged_at, pkg = opt('package'), now = Date.now();
  if (merged && pkg && existsSync(pkg)) {
    const digest = 'sha256:' + createHash('sha256').update(readFileSync(pkg)).digest('hex');
    events.push({ id: 'pkg', type: 'artifact.published', time: now, source: 'pipeline', data: { repo: cfg.repo, sha, digest, signed: existsSync(join(dirname(pkg), 'verified')), sbom: existsSync(join(dirname(pkg), 'sbom.spdx.json')) } });
  }
  const state = F.project([...setup, ...events]), change = state.changes[`${cfg.repo}#${pr.number}`], out = render(cfg, state, change, now, notes, merged);
  console.log(out.text);
  if (process.env.GITHUB_STEP_SUMMARY) appendFileSync(process.env.GITHUB_STEP_SUMMARY, out.text + '\n');
  if (process.env.GITHUB_ACTIONS) console.log(`::${out.ready ? 'notice' : 'warning'} title=Factory::${out.text.split('\n')[0].slice(3)}`);
  if (cfg.gate === 'watch') return;
  // A pull request fails only on something wrong; waiting for a person is not a failure. A release needs a clear go.
  if (merged ? out.decision !== 'go' : out.next.some(x => x.status === 'fail')) process.exit(1);
}
if (process.argv[1] && fileURLToPath(import.meta.url) === process.argv[1]) main().catch(e => die(`Stop: ${e.message}`, 1));
