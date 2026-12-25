#!/usr/bin/env python3
"""The SSH store module's libssh2 and crypto against a real OpenSSH server (npm run ssh:test).

Builds the module's own sources (firmware/components/libssh2, NAP_MODULE) with WSL's gcc and runs them against Git
for Windows' sshd on 127.0.0.1, once per key exchange, host key, cipher and private key format the app offers.
A password login needs paramiko (OpenSSH as a plain user cannot check passwords): skipped without it.
Needs: WSL with gcc, Git for Windows, ESP-IDF's mbedTLS sources. Keys are made for the run and deleted with it."""
from concurrent.futures import ThreadPoolExecutor
import glob, io, os, shutil, socket, subprocess, sys, tarfile, tempfile, threading, time

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
LIB = os.path.join(ROOT, "firmware", "components", "libssh2")
IDF = os.environ.get("IDF_PATH", "C:/esp/esp-idf")
GIT = next((d for d in ("C:/Program Files/Git", os.path.expandvars("%LOCALAPPDATA%/Programs/Git")) if os.path.exists(d + "/usr/bin/sshd.exe")), None)
WSL = ["wsl", "-e"]
LINES = 20000
WANT = "".join(f"line {i}\n" for i in range(LINES)).encode() + b"end\n"


def wp(p):
    p = os.path.abspath(p).replace("\\", "/")
    return f"/mnt/{p[0].lower()}{p[2:]}"


def mp(p):                     # Git's own spelling, for sshd
    p = os.path.abspath(p).replace("\\", "/")
    return f"/{p[0].lower()}{p[2:]}"


def digest(data):
    s = 0
    for c in data:
        s = (s * 31 + c) & 0xFFFFFFFF
    return s


def build(out):
    """Everything goes to WSL as one tar and is compiled there: reading Windows files from WSL is slow."""
    mb = IDF.replace("\\", "/") + "/components/mbedtls/mbedtls"
    skip = ("openssl.c", "libgcrypt.c", "wincng.c", "os400qc3.c")
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as t:
        for src, dst in ((LIB + "/upstream/include", "inc"), (LIB + "/upstream/src", "src"), (mb + "/include", "mbinc"), (mb + "/library", "library")):
            t.add(src, dst, filter=lambda i: None if os.path.basename(i.name) in skip else i)
        for f in glob.glob(LIB + "/*.[ch]") + [os.path.join(ROOT, "tools", "ssh-host", "client.c")]:
            t.add(f, "own/" + os.path.basename(f))
    sh = """set -e
D=$(mktemp -d); trap 'rm -rf $D' EXIT; cd $D; tar xf -; mkdir o
ls src/*.c own/*.c | grep -v agent_win | xargs -P 6 -I{} sh -c 'gcc -O1 -g -w -D_GNU_SOURCE -DNAP_MODULE -DHAVE_CONFIG_H -DLIBSSH2_MBEDTLS -DMBEDTLS_ALLOW_PRIVATE_ACCESS \\
  -D__sfeof=feof_unlocked -fsanitize=address,undefined -fno-sanitize=alignment -Iown -Iinc -Isrc -Imbinc -Ilibrary -c {} -o o/$(basename {}).o'
gcc -fsanitize=address,undefined o/*.o -o client
cp client "$1"
"""
    r = subprocess.run(WSL + ["bash", "-c", sh, "build", wp(out)], input=buf.getvalue(), capture_output=True)
    if r.returncode:
        sys.exit("ssh: build failed\n" + (r.stdout + r.stderr).decode("utf-8", "replace")[-3000:])


def pipe(a, b):
    try:
        while True:
            d = a.recv(65536)
            if not d:
                break
            b.sendall(d)
    except OSError as e:
        if os.environ.get("SSH_DEBUG"): print("bridge:", e)
    try: b.shutdown(socket.SHUT_WR)            # only this direction: what the other still carries must arrive
    except OSError: pass


def session(exe, server_port, args):
    with socket.socket() as t:
        t.bind(("127.0.0.1", 0)); port = t.getsockname()[1]
    c = subprocess.Popen(WSL + [wp(exe), str(port), *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    first = c.stdout.readline()
    if "ready" not in first:
        return False, first + c.stdout.read()
    for _ in range(50):
        try: a = socket.create_connection(("127.0.0.1", port), 2); break
        except OSError: time.sleep(0.1)
    b = socket.create_connection(("127.0.0.1", server_port), 5)
    a.settimeout(None); b.settimeout(None)     # the timeouts were for connecting: a slow handshake is silent for seconds
    ts = [threading.Thread(target=pipe, args=x, daemon=True) for x in ((a, b), (b, a))]
    for t in ts: t.start()
    try: out = c.communicate(timeout=45)[0]
    except subprocess.TimeoutExpired:
        c.kill(); return False, "timeout"
    return c.returncode == 0 and f"OK {len(WANT)} bytes sum {digest(WANT):08x}" in out, out.strip()


def keygen(path, *a):
    subprocess.run([GIT + "/usr/bin/ssh-keygen.exe", "-q", "-f", path, *a], check=True, capture_output=True)


def main():
    if not GIT: sys.exit("ssh: Git for Windows (its sshd) is needed")
    tmp = tempfile.mkdtemp(prefix="nssh-")
    bad = 0
    try:
        exe = os.environ.get("SSH_CLIENT") or os.path.join(tmp, "client")     # SSH_CLIENT: keep / reuse a built client
        if not os.path.exists(exe): build(exe)
        k = lambda n: os.path.join(tmp, n)
        keygen(k("h_ec"), "-t", "ecdsa", "-b", "256", "-N", ""); keygen(k("h_rsa"), "-t", "rsa", "-b", "2048", "-N", "")
        keygen(k("u_rsa_pem"), "-t", "rsa", "-b", "2048", "-m", "PEM", "-N", "")
        keygen(k("u_rsa_pp"), "-t", "rsa", "-b", "2048", "-m", "PEM", "-N", "secret pass")
        keygen(k("u_ec_pem"), "-t", "ecdsa", "-b", "256", "-m", "PEM", "-N", "")
        keygen(k("u_ec_ossh"), "-t", "ecdsa", "-b", "384", "-N", "")
        with open(k("auth"), "wb") as f:
            for p in glob.glob(tmp + "/u_*.pub"): f.write(open(p, "rb").read())
        os.remove(k("u_rsa_pem.pub"))                          # RSA: the public half comes from the private key
        with open(k("out.txt"), "wb") as f: f.write(WANT)
        user = subprocess.run([GIT + "/usr/bin/whoami.exe"], capture_output=True, text=True).stdout.strip()
        E = ("ecdh-sha2-nistp256", "h_ec", "aes256-ctr", "hmac-sha2-256")
        cases = [(*E, "u_rsa_pem", "-"), ("ecdh-sha2-nistp384", "h_ec", "aes128-ctr", "hmac-sha2-512", "u_ec_pem", "-"),
                 ("ecdh-sha2-nistp521", "h_rsa", "aes256-ctr", "hmac-sha2-256-etm@openssh.com", "u_ec_ossh", "-"),
                 ("diffie-hellman-group14-sha256", "h_rsa", "aes256-ctr", "hmac-sha2-256", "u_rsa_pp", "secret pass"),
                 ("diffie-hellman-group-exchange-sha256", "h_ec", "chacha20-poly1305@openssh.com", "hmac-sha2-256", "u_ec_pem", "-")]
        def case(n, kex, hk, ci, mac, key, pp):
            with socket.socket() as t:
                t.bind(("127.0.0.1", 0)); sp = t.getsockname()[1]
            cfg, log = k(f"sshd{n}.conf"), k(f"sshd{n}.log")
            open(cfg, "w", newline="\n").write(f"ListenAddress 127.0.0.1\nPort {sp}\nHostKey {mp(k(hk))}\nAuthorizedKeysFile {mp(k('auth'))}\nStrictModes no\n"
                f"PasswordAuthentication no\nPidFile none\nKexAlgorithms {kex}\nCiphers {ci}\nMACs {mac}\nForceCommand /usr/bin/cat {mp(k('out.txt'))}\n")
            with open(log, "wb") as lf:
                d = subprocess.Popen([GIT + "/usr/bin/sshd.exe", "-D", "-e", "-f", mp(cfg)], stdout=subprocess.DEVNULL, stderr=lf)
                for _ in range(80):
                    if b"listening" in open(log, "rb").read(): break
                    time.sleep(0.1)
                try: ok, out = session(exe, sp, [user, "key", wp(k(key)), pp])
                finally: d.terminate(); d.wait()
            text = ("  ok   " if ok else "  FAIL ") + f"{kex}, {hk[2:]} host, {ci}, {key}"
            if ok: return ok, text + ": " + next((l.rsplit(", ", 1)[1] for l in out.splitlines() if l.endswith(" ms")), "")
            return ok, text + "\n       " + out.replace("\n", "\n       ")[:1800] + "\n       sshd: " + open(log, errors="replace").read()[-300:].replace(user, "<user>")
        with ThreadPoolExecutor(3) as pool:
            for ok, text in pool.map(lambda c: case(*c), [(i, *c) for i, c in enumerate(cases)]):
                bad += not ok
                print(text)
        bad += password(exe)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"ssh: {'all sessions passed' if not bad else str(bad) + ' failed'}")
    sys.exit(1 if bad else 0)


def password(exe):
    try: import paramiko
    except ImportError: print("  skip password (no paramiko)"); return 0
    class S(paramiko.ServerInterface):
        def check_auth_password(self, u, p): return paramiko.AUTH_SUCCESSFUL if (u, p) == ("ada", "pa ss") else paramiko.AUTH_FAILED
        def get_allowed_auths(self, u): return "password"
        def check_channel_request(self, kind, i): return paramiko.OPEN_SUCCEEDED
        def check_channel_exec_request(self, ch, cmd):
            threading.Thread(target=lambda: (time.sleep(0.1), ch.sendall(WANT), ch.shutdown_write(), ch.send_exit_status(0)), daemon=True).start(); return True
    key, bad = paramiko.RSAKey.generate(2048), 0
    for pw, want in (("pa ss", True), ("wrong", False)):
        l = socket.socket(); l.bind(("127.0.0.1", 0)); l.listen(1)
        def serve():
            t = paramiko.Transport(l.accept()[0]); t.add_server_key(key)
            try: t.start_server(server=S())
            except Exception: pass
        threading.Thread(target=serve, daemon=True).start()
        ok, out = session(exe, l.getsockname()[1], ["ada", "pw", pw])
        good = ok if want else (not ok and "FAIL auth" in out)
        bad += not good
        print(("  ok   " if good else "  FAIL ") + f"password: {'accepted' if want else 'wrong one refused'}" + ("" if good else "\n       " + out[-800:]))
    return bad


main()
