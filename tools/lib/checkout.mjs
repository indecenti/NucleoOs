// Where the things that live beside a checkout are, also from a git worktree: a worktree sits in its own folder,
// without the neighbours and the git-ignored build outputs of the main checkout.
import { execFileSync } from 'node:child_process';
import { existsSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';

// The main checkout this one belongs to (itself when it is not a worktree, or not a git checkout).
export function mainCheckout(root) {
  try {
    const common = execFileSync('git', ['rev-parse', '--git-common-dir'], { cwd: root, encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }).trim();
    return dirname(resolve(root, common));
  } catch { return root; }
}

// The store repository (indecenti/nucleoos-cardputer-store): NUCLEO_CARDPUTER_STORE_REPO, else the folder beside
// this checkout, else the one beside its main checkout. The path is returned even when nothing is there.
export function storeRepo(root) {
  if (process.env.NUCLEO_CARDPUTER_STORE_REPO) return process.env.NUCLEO_CARDPUTER_STORE_REPO;
  const beside = (r) => join(r, '..', 'nucleoos-cardputer-store');
  return existsSync(beside(root)) ? beside(root) : beside(mainCheckout(root));
}
