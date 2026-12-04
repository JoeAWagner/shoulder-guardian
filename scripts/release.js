#!/usr/bin/env node
/**
 * release.js — build + tag + publish a GitHub Release
 *
 * Usage:
 *   npm run release                  (uses version from package.json)
 *   npm run release -- --notes "What changed"
 *   npm run release -- --dry-run     (build only, skip git + GitHub steps)
 *
 * Requirements:
 *   - gh CLI installed and authenticated  (winget install GitHub.cli → gh auth login)
 *   - git remote "origin" pointing to GitHub repo
 *
 * Windows and Mac builds share one release: run this on the first machine to
 * create it, then pull and run it on the other with the same version.  The
 * second run sees the tag and adds its files instead of creating a release.
 */

'use strict';

const { execSync, spawnSync } = require('child_process');
const fs   = require('fs');
const path = require('path');

// ── Parse args ────────────────────────────────────────────────
const args     = process.argv.slice(2);
const dryRun   = args.includes('--dry-run');
const notesIdx = args.indexOf('--notes');
const cliNotes = notesIdx !== -1 ? args[notesIdx + 1] : null;

// ── Helpers ───────────────────────────────────────────────────
function run(cmd, opts = {}) {
  console.log(`  > ${cmd}`);
  try {
    return execSync(cmd, { stdio: 'inherit', cwd: ROOT, ...opts });
  } catch (e) {
    console.error(`\n✖ Command failed: ${cmd}`);
    process.exit(1);
  }
}

function runCapture(cmd) {
  try {
    return execSync(cmd, { cwd: ROOT, encoding: 'utf8', stdio: ['pipe','pipe','pipe'] }).trim();
  } catch {
    return '';
  }
}

function check(cmd, hint) {
  const result = spawnSync(cmd.split(' ')[0], cmd.split(' ').slice(1), { stdio: 'pipe' });
  if (result.error || result.status !== 0) {
    console.error(`\n✖ Required tool not found: ${cmd.split(' ')[0]}`);
    console.error(`  ${hint}`);
    process.exit(1);
  }
}

function step(msg) {
  console.log(`\n── ${msg}`);
}

// ── Root & package ────────────────────────────────────────────
const ROOT    = path.resolve(__dirname, '..');
const pkg     = JSON.parse(fs.readFileSync(path.join(ROOT, 'package.json'), 'utf8'));
const VERSION = pkg.version;
const TAG     = `v${VERSION}`;
const NAME    = pkg.build?.productName || pkg.name;

console.log(`\n╔══════════════════════════════════════╗`);
console.log(`║  ${NAME} — Release ${TAG}`.padEnd(38) + '║');
if (dryRun) console.log(`║  DRY RUN — skipping git & GitHub   ║`);
console.log(`╚══════════════════════════════════════╝`);

// ── Preflight checks ──────────────────────────────────────────
step('Checking tools');
check('git --version',  'Install git from https://git-scm.com');
if (!dryRun) check('gh --version', 'Install GitHub CLI: winget install GitHub.cli\nThen run: gh auth login');

// Check gh is authenticated
if (!dryRun) {
  const authStatus = runCapture('gh auth status');
  if (!authStatus.includes('Logged in')) {
    console.error('\n✖ GitHub CLI is not authenticated. Run: gh auth login');
    process.exit(1);
  }
}

// Check for uncommitted changes
step('Checking git status');
const dirty = runCapture('git status --porcelain');
if (!dryRun) run('git fetch --tags origin');
const tagExists = runCapture(`git tag -l ${TAG}`) === TAG;
// The tag may only be reused to add this platform's build of the same code
const addToRelease = tagExists && !dirty &&
  runCapture(`git rev-parse ${TAG}^{commit}`) === runCapture('git rev-parse HEAD');
if (tagExists && !addToRelease && !dryRun) {
  console.error(`\n✖ Tag ${TAG} already exists for different code.`);
  console.error('  New release: bump the version in package.json.');
  console.error(`  Adding this platform's files: git checkout ${TAG}, with no local changes.`);
  process.exit(1);
}
if (dirty) {
  console.log('  Uncommitted changes detected — creating release commit...');
  if (!dryRun) {
    run('git add .');
    run(`git commit -m "Release ${TAG}"`);
  } else {
    console.log('  [dry-run] would commit all changes');
  }
} else {
  console.log('  Working tree clean.');
}

// ── Tag ───────────────────────────────────────────────────────
step(`Tagging ${TAG}`);
if (addToRelease) {
  console.log(`  ${TAG} already points at this commit — adding to its release.`);
} else if (!dryRun) {
  run(`git tag ${TAG}`);
  run('git push origin main');
  run(`git push origin ${TAG}`);
} else {
  console.log(`  [dry-run] would tag ${TAG} and push`);
}

// ── Build ─────────────────────────────────────────────────────
step('Building');
const platform = process.platform;
const buildCmd = platform === 'darwin' ? 'npm run build-mac' : 'npm run build-win';
console.log(`  Platform: ${platform} → ${buildCmd}`);
run(buildCmd);

// ── Find build artifacts ──────────────────────────────────────
step('Finding build artifacts');
const distDir = path.join(ROOT, 'dist');
const exts    = platform === 'darwin' ? ['.dmg', '.zip'] : ['.exe'];   // Mac updates install from the .zip
const files   = fs.readdirSync(distDir)
  .filter(f => exts.some(e => f.endsWith(e)) && !f.startsWith('.') && f.includes(VERSION))
  .map(f => path.join(distDir, f));

if (!files.length) {
  console.error('✖ No build artifacts found in dist/');
  process.exit(1);
}

// Also upload .blockmap files — required for differential (faster) updates
const blockmaps = fs.readdirSync(distDir)
  .filter(f => f.endsWith('.blockmap') && f.includes(VERSION))
  .map(f => path.join(distDir, f));
files.push(...blockmaps);

// Also upload latest.yml — required by electron-updater to detect new releases
const ymlName = platform === 'darwin' ? 'latest-mac.yml' : 'latest.yml';
const ymlPath = path.join(distDir, ymlName);
if (fs.existsSync(ymlPath) && fs.readFileSync(ymlPath, 'utf8').includes(`version: ${VERSION}\n`)) {
  files.push(ymlPath);
} else {
  console.error(`✖ dist/${ymlName} is missing or not for ${VERSION} — auto-update would break.`);
  process.exit(1);
}

files.forEach(f => console.log(`  Found: ${path.basename(f)}`));

// ── Release notes ─────────────────────────────────────────────
const notes = cliNotes ||
  `## ${NAME} ${TAG}\n\n` +
  `Built for ${platform === 'darwin' ? 'macOS' : 'Windows'} on ${new Date().toISOString().slice(0,10)}.\n\n` +
  `### Files\n` +
  files.map(f => `- \`${path.basename(f)}\``).join('\n');

// ── Publish GitHub Release ────────────────────────────────────
step('Publishing GitHub Release');
if (!dryRun) {
  const fileArgs = files.map(f => `"${f}"`).join(' ');
  if (addToRelease && runCapture(`gh release view ${TAG} --json tagName -q .tagName`) === TAG)
    run(`gh release upload ${TAG} ${fileArgs}`);
  else
    run(`gh release create ${TAG} ${fileArgs} --title "${NAME} ${TAG}" --notes "${notes.replace(/"/g, '\\"')}"`);
  console.log(`\n✔ Release published: https://github.com/${runCapture('gh repo view --json nameWithOwner -q .nameWithOwner')}/releases/tag/${TAG}`);
} else {
  console.log(`  [dry-run] would publish release ${TAG} with ${files.length} artifact(s)`);
  console.log('\n✔ Dry run complete — no changes made.');
}
