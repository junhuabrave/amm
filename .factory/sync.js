/* Read one repository's record from GitHub's API and turn it into factory events.
   Pull, not push: nothing has to be hosted, and nobody can send us a forged webhook. */
import './core.js';
const F = globalThis.Factory, at = s => Date.parse(s);
const AGENT_EMAILS = /^(noreply@anthropic\.com|.*\+copilot@users\.noreply\.github\.com)$/i;
export const OWN_FILES = /^(\.factory\/|\.github\/workflows\/|factory\.yaml$)/;
const GENERATED = /^(\.factory\/|observability\/|architecture\/)/;
const COMMAND = /^\/(approve|release|design-ok)(?:\s+([0-9a-f]{7,40}))?\s*$/m;

/* A comment counts as a person's decision only when it was typed on GitHub itself. An AI agent or tool that
   writes through a GitHub App, even with the owner's account, leaves the app's name on the comment. */
export function decisionIn(comment, commits) {
  const m = String(comment.body || '').match(COMMAND);
  if (!m || !['OWNER', 'MEMBER', 'COLLABORATOR'].includes(comment.author_association)) return null;
  if (comment.performed_via_github_app || comment.user?.type !== 'User') return { refused: `${comment.user?.login} used an app or bot, so /${m[1]} does not count` };
  if (comment.updated_at && comment.created_at !== comment.updated_at) return { refused: `/${m[1]} was edited after posting, so it does not count` };
  const sha = m[2] && commits.find(c => c.startsWith(m[2]));
  if (m[1] !== 'design-ok' && !sha) return { refused: `/${m[1]} must name the commit, for example /${m[1]} ${commits.at(-1)?.slice(0, 7)}` };
  return { word: m[1], sha, by: comment.user.login };
}

export async function syncRepo(cfg, api, { since = 0, pulls = null } = {}) {
  const repo = cfg.repo, out = [], notes = [];
  const all = async path => { const r = []; for (let p = 1; p <= 20; p++) { const x = await api(`/repos/${repo}${path}${path.includes('?') ? '&' : '?'}per_page=100&page=${p}`); const l = Array.isArray(x) ? x : x.check_runs || []; r.push(...l); if (l.length < 100) break; } return r; };
  const put = (id, type, time, data) => out.push({ id: `sync:${repo}:${id}`, type, time, source: `github:${repo}`, data });

  if (cfg.tickets === 'github') for (const i of await all('/issues?state=all')) {
    if (i.pull_request || at(i.created_at) < since) continue;
    const key = `${cfg.jira}-${i.number}`, type = (i.labels || []).some(l => l.name === 'bug') ? 'fix' : (i.labels || []).some(l => /^(reliability|security)$/.test(l.name)) ? 'reliability' : 'feature';
    put(`issue:${i.number}`, 'work.updated', at(i.created_at), { key, title: i.title, type, status: 'In Progress', criteria: /acceptance criteria/i.test(i.body || ''), assignee: i.assignee?.login });
    if (i.closed_at) put(`issue:${i.number}:closed`, 'work.updated', at(i.closed_at), { key, status: i.state_reason === 'not_planned' ? 'Dropped' : 'Done' });
  }

  const list = pulls || (await all('/pulls?state=all')).filter(p => at(p.created_at) >= since).map(p => p.number);
  for (const number of list) {
    const p = await api(`/repos/${repo}/pulls/${number}`), base = { repo, number }, commits = await all(`/pulls/${number}/commits`), files = await all(`/pulls/${number}/files`);
    const shas = commits.map(c => c.sha), person = p.user.login;
    const byAgent = p.user.type === 'Bot' || commits.some(c => AGENT_EMAILS.test(c.commit.author?.email || '') || c.author?.type === 'Bot' || /^Co-Authored-By: (Claude|Copilot)/im.test(c.commit.message));
    const author = byAgent ? (p.user.type === 'Bot' ? p.user.login : 'agent:claude') : person;
    const size = files.filter(f => !GENERATED.test(f.filename)).reduce((n, f) => n + f.additions + f.deletions, 0);
    const key = F.workKey(cfg, p.title, p.body, p.head.ref);
    put(`pr:${number}`, 'change.updated', at(p.created_at), { ...base, title: p.title, author, agent: byAgent, opener: person, sha: shas[0] || p.head.sha, size, key, migration: (p.labels || []).some(l => l.name === 'schema-change'), rules: files.some(f => OWN_FILES.test(f.filename)), firstCommitAt: Math.min(at(p.created_at), ...commits.map(c => at(c.commit.author.date))) });
    let last = at(p.created_at);  // GitHub lists commits in order; clocks on laptops do not always agree
    for (const c of commits.slice(1)) put(`pr:${number}:${c.sha}`, 'change.updated', last = Math.max(last + 1, at(c.commit.committer.date)), { ...base, author, sha: c.sha });
    for (const r of await all(`/pulls/${number}/reviews`)) if (['APPROVED', 'CHANGES_REQUESTED', 'DISMISSED'].includes(r.state))
      put(`review:${r.id}`, 'change.reviewed', at(r.submitted_at), { ...base, by: r.user.login, agent: r.user.type === 'Bot', sha: r.commit_id, approved: r.state === 'APPROVED' });
    if (p.merged_at) put(`merged:${number}`, 'change.merged', at(p.merged_at), { ...base, sha: p.merge_commit_sha, by: p.merged_by?.login });
    for (const c of await all(`/issues/${number}/comments`)) {
      const d = decisionIn(c, [...shas, p.merge_commit_sha].filter(Boolean));
      if (!d) continue;
      if (d.refused) { notes.push(d.refused); continue; }
      const role = cfg.sre.includes(d.by) ? 'sre' : 'owner', change = `${repo}#${number}`;
      if (d.word === 'approve') put(`comment:${c.id}`, 'change.reviewed', at(c.created_at), { ...base, by: d.by, sha: d.sha, approved: true });
      if (d.word === 'release') put(`comment:${c.id}`, 'release.approved', Math.max(at(c.created_at), at(p.merged_at) + 1 || 0), { change, by: d.by, role });
      if (d.word === 'design-ok' && role === 'sre' && key) put(`comment:${c.id}`, 'design.reviewed', at(c.created_at), { key, ok: true, by: d.by, note: 'Accepted on the pull request' });
    }
    for (const sha of new Set([p.head.sha, p.merged_at && p.merge_commit_sha].filter(Boolean))) for (const k of await all(`/commits/${sha}/check-runs?filter=latest`)) {
      if (k.status !== 'completed' || k.app?.slug !== 'github-actions' || !['success', 'failure', 'timed_out'].includes(k.conclusion)) continue;
      const ok = k.conclusion === 'success', time = at(k.completed_at), id = `check:${k.id}`;
      if (k.name === 'test' || k.name === 'scan') put(id, 'check.finished', time, { repo, sha, check: k.name, ok });
      if (k.name === 'staging') put(id, 'deploy.updated', time, { id: `staging-${sha.slice(0, 12)}`, repo, sha, env: 'staging', state: ok ? 'succeeded' : 'failed' });
      if (k.name === 'drill') put(id, 'drill.finished', time, { service: cfg.service, ok, by: 'pipeline' });
    }
  }
  for (const r of await all('/releases')) {
    const sha = r.target_commitish, asset = (r.assets || []).find(a => a.name.endsWith('.tar.gz'));
    if (!/^[0-9a-f]{40}$/.test(sha) || !asset?.digest || at(r.published_at) < since) continue;
    // Only the pipeline can publish here, and it does so after the gate has checked the signature.
    if (r.author?.login === 'github-actions[bot]') put(`release:${r.id}`, 'artifact.published', at(r.published_at) - 1, { repo, sha, digest: asset.digest, signed: true, sbom: true });
  }
  for (const d of await all('/deployments')) {
    if (d.environment !== 'production' || at(d.created_at) < since) continue;
    for (const st of await all(`/deployments/${d.id}/statuses`)) {
      const state = { in_progress: 'running', success: 'succeeded', failure: 'failed', error: 'failed' }[st.state];
      if (state) put(`deploy:${st.id}`, 'deploy.updated', at(st.created_at), { id: `gh-${d.id}`, repo, sha: d.sha, env: 'production', state });
    }
  }
  return { events: out, notes };
}
