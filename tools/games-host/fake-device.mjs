// The device the web games talk to, for the host tests: /api/fs as the firmware answers it (a listing of {name, type,
// size}, a move that refuses an existing target, a delete that is NOT recursive) and /api/system/caps. The games load
// the shell's REAL nucleo-fs.js and nucleo-caps.js (tools/lib/web-paths-loader.mjs) on top of it, so a change in either
// is tested here too. `other(path, opts)` answers whatever is not listed: a value for 200, null for 404.
export function fakeDevice({ caps = [], dirs: seed = [], other = () => null } = {}) {
  const files = new Map(), dirs = new Set(['/data', ...seed]), log = [];
  const norm = (p) => p.replace(/\/+$/, '');
  const parent = (p) => p.replace(/\/[^/]*$/, '') || '/';
  const kids = (dir) => {
    const e = [];
    for (const d of dirs) if (d !== dir && parent(d) === dir) e.push({ name: d.slice(dir.length + 1), type: 'dir', size: 0 });
    for (const [f, t] of files) if (parent(f) === dir) e.push({ name: f.slice(dir.length + 1), type: 'file', size: Buffer.byteLength(t) });
    return e;
  };
  const json = (o, status = 200) => new Response(JSON.stringify(o), { status });
  globalThis.fetch = async (url, opts = {}) => {
    const u = new URL(url, 'http://device'), route = u.pathname, path = norm(u.searchParams.get('path') || '');
    if (route === '/api/system/caps') return json({ api: 1, edition: 'cardputer', version: '0.8.14', caps, limits: { max_inflight: 2 } });
    if (!route.startsWith('/api/fs/')) {
      const r = await other(route, opts);
      return r == null ? json({}, 404) : json(r);
    }
    log.push({ route, path });
    switch (route) {
      case '/api/fs/read': return files.has(path) ? new Response(files.get(path)) : json({}, 404);
      case '/api/fs/list': return dirs.has(path) ? json({ entries: kids(path) }) : json({}, 404);
      case '/api/fs/mkdir': dirs.add(path); return json({ ok: true });
      case '/api/fs/write': {
        const text = await new Response(opts.body).text();
        for (let d = parent(path); d !== '/'; d = parent(d)) dirs.add(d);      // the firmware makes the folders
        files.set(path, text);
        return json({ ok: true });
      }
      case '/api/fs/move': {
        const from = norm(u.searchParams.get('from') || ''), to = norm(u.searchParams.get('to') || '');
        if (!files.has(from)) return json({}, 404);
        if (files.has(to)) return json({ error: 'destination exists' }, 500);
        files.set(to, files.get(from)); files.delete(from);
        return json({ ok: true });
      }
      case '/api/fs/delete':
        if (files.delete(path)) return json({ ok: true });
        if (!dirs.has(path)) return json({}, 404);
        if (kids(path).length) return json({ error: 'directory not empty' }, 500);
        dirs.delete(path);
        return json({ ok: true });
      default: return json({}, 404);
    }
  };
  return { files, dirs, log, json: (p) => (files.has(p) ? JSON.parse(files.get(p)) : null) };
}
