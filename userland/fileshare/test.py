#!/usr/bin/env python3
"""Runs redwood-share on this computer in a throwaway folder and checks it from outside, misuse included."""
import hashlib, http.client, os, re, socket, subprocess, sys, tempfile, time, urllib.parse

binary, interface = sys.argv[1], sys.argv[2]
PORT = 18088
ip = re.search(r"inet (\S+)", subprocess.run(["ifconfig", interface], capture_output=True, text=True).stdout)[1]
top = tempfile.mkdtemp(prefix="share-test-")
d = top + "/Shared"
os.mkdir(d)
open(top + "/secret.txt", "w").write("outside")
os.symlink(top + "/secret.txt", d + "/link.txt")
open(d + "/.hidden", "w").write("hidden")
open(d + "/.part-old", "w").write("cut off")
os.mkdir(d + "/Folder")
run = lambda: subprocess.Popen([binary, "--dir", d, "--interface", interface, "--port", str(PORT), "--code-file", top + "/code"],
                               stdout=open(top + "/log", "a"))
p = run()
bad = []


def check(what, ok, detail=""):
    print(("ok    " if ok else "FAIL  ") + what + (f"   {detail}" if not ok else ""))
    ok or bad.append(what)


def ask(method, path, body=None, host=None, cookie=None, **headers):
    c = http.client.HTTPConnection(ip, PORT, timeout=20)
    h = {k.replace("_", "-"): v for k, v in headers.items()}
    h["Host"] = host or f"{ip}:{PORT}"
    if cookie:
        h["Cookie"] = cookie
    c.request(method, path, body, h)
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, data, r


for _ in range(50):
    try:
        ask("GET", "/")
        break
    except OSError:
        time.sleep(0.1)
try:
    code = open(top + "/code").read()
    check("the code has six digits and is private", re.fullmatch(r"\d{6}", code) and os.stat(top + "/code").st_mode & 0o777 == 0o600)
    note = open(d + "/How to connect.txt").read()
    check("the note has the address and the code", f"http://{ip}:{PORT}" in note and code in note)
    check("a leftover upload is removed at the start", not os.path.exists(d + "/.part-old"))
    check("not reachable on localhost", socket.socket().connect_ex(("127.0.0.1", PORT)) != 0)

    s, b, r = ask("GET", "/")
    check("a browser will name the page when it posts the code", r.getheader("Referrer-Policy") == "same-origin")
    check("without a code: the code page, no file names", s == 200 and b"Connect to the phone" in b and b"<li>" not in b)
    for path in ("/get/a.txt", "/view/a.jpg"):
        check(f"without a code: no {path}", b"Connect to the phone" in ask("GET", path)[1])
    check("without a code: no upload", ask("PUT", "/upload?name=x", b"x")[0] == 401 and not os.path.exists(d + "/x"))
    check("a made-up cookie is refused", b"Connect to the phone" in ask("GET", "/", cookie="share=" + "0" * 32)[1])
    form = {"Content_Type": "application/x-www-form-urlencoded"}
    check("a wrong code is refused", ask("POST", "/login", "code=abc", **form)[0] == 403)
    check("another site cannot log in", ask("POST", "/login", "code=" + code, Origin="http://evil.example", **form)[0] == 403)
    check("a foreign host name is refused", ask("GET", "/", host=f"evil.example:{PORT}")[0] == 421)

    s, _, r = ask("POST", "/login", "code=" + code, Origin=f"http://{ip}:{PORT}", **form)
    cookie = r.getheader("Set-Cookie") or ""
    check("the right code opens", s == 303 and "HttpOnly" in cookie and "SameSite=Strict" in cookie, str(s))
    cookie = cookie.split(";")[0]
    go = lambda m, path, body=None, **h: ask(m, path, body, cookie=cookie, **h)

    page = go("GET", "/")[1].decode()
    check("the list hides the note, links, hidden files and folders",
          not any(x in page for x in ("How%20to", "link.txt", ".hidden", "Folder")) and "No files yet" in page)
    big = os.urandom(30_000_000)
    s, b, _ = go("PUT", "/upload?name=" + urllib.parse.quote("Grüße 🎉.mov"), big)
    check("upload 30 MB", s == 201 and b.decode() == "Grüße 🎉.mov", f"{s} {b[:80]}")
    link = re.search(r'/get/([^"]+)', go("GET", "/")[1].decode())[1]
    s, b, r = go("GET", "/get/" + link)
    check("download gives the same bytes", s == 200 and hashlib.sha256(b).digest() == hashlib.sha256(big).digest())
    check("... as an attachment with its length", r.getheader("Content-Length") == str(len(big)) and r.getheader("Content-Disposition").startswith("attachment"))
    s, b, r = go("GET", "/view/" + link, Range="bytes=100-199")
    check("a part of a video", s == 206 and b == big[100:200] and r.getheader("Content-Range") == f"bytes 100-199/{len(big)}", f"{s} {len(b)}")
    check("a part past the end", go("GET", "/view/" + link, Range="bytes=99999999-")[0] == 416)
    s, b, r = go("HEAD", "/get/" + link)
    check("HEAD", s == 200 and not b and r.getheader("Content-Length") == str(len(big)))
    check("an empty file", go("PUT", "/upload?name=empty.txt", b"")[0] == 201 and go("GET", "/get/empty.txt")[1] == b"")

    check("the same name twice keeps both",
          [go("PUT", "/upload?name=a.txt", x)[1] for x in (b"one", b"two")] == [b"a.txt", b"a 2.txt"] and open(d + "/a.txt").read() == "one")
    s, b, _ = go("PUT", "/upload?name=" + urllib.parse.quote("../../evil.txt", safe=""), b"x")
    check("an upload cannot leave the folder", b == b"evil.txt" and os.path.exists(d + "/evil.txt") and not os.path.exists(os.path.dirname(top) + "/evil.txt"))
    for n in ("How to connect.txt", "how to connect.TXT"):
        go("PUT", "/upload?name=" + urllib.parse.quote(n), b"fake")
    check("the note cannot be replaced", open(d + "/How to connect.txt").read() == note)
    go("PUT", "/upload?name=" + urllib.parse.quote('<img src=x onerror=alert(1)>".jpg'), b"x")
    check("a name cannot put code in the page", "<img" not in go("GET", "/")[1].decode())
    for path in ("/get/link.txt", "/get/.hidden", "/get/Folder", "/get/..%2Fsecret.txt", "/get/../secret.txt", "/get/%2e%2e%2fsecret.txt",
                 "/get/" + urllib.parse.quote(top + "/secret.txt", safe=""), "/get/How%20to%20connect.txt", "/get/a.txt%00", "/get/%ff", "/nope"):
        s, b, _ = go("GET", path)
        check(f"refused: {path[:45]}", s == 404 and b"outside" not in b, f"{s} {b[:60]}")
    note_text = 'look: https://a.example/?a=1&b=2 <script>alert(1)</script> javascript:alert(2)'
    go("PUT", "/upload?name=Text.txt", note_text.encode())
    os.symlink(top + "/secret.txt", d + "/other.txt")
    open(d + "/long.txt", "w").write("LONG" * 20000)
    open(d + "/binary.txt", "wb").write(b"BIN\xff\xfe\x00")
    page = go("GET", "/")[1].decode()
    check("a text is shown, its link works, nothing in it runs",
          '<a href="https://a.example/?a=1&amp;b=2" target=_blank rel="noopener noreferrer">' in page
          and "<script>alert" not in page and "&lt;script&gt;" in page and 'href="javascript' not in page)
    check("no text of a link outside, a long or a broken file", not any(x in page for x in ("outside", "LONGLONG", "BIN")))
    check("the code is not on the page", code not in page)
    check("no texts without the code", b"a.example" not in ask("GET", "/")[1])
    check("nothing can be deleted", go("DELETE", "/get/a.txt")[0] == 405 and os.path.exists(d + "/a.txt"))
    check("another site cannot upload", go("PUT", "/upload?name=csrf", b"x", Origin="http://evil.example")[0] == 403 and not os.path.exists(d + "/csrf"))

    k = socket.create_connection((ip, PORT))
    k.sendall(f"PUT /upload?name=cut.bin HTTP/1.1\r\nHost: {ip}:{PORT}\r\nCookie: {cookie}\r\nContent-Length: 1000000\r\n\r\n".encode() + b"x" * 5000)
    time.sleep(0.5)
    k.close()
    time.sleep(1)
    check("a cut-off upload leaves nothing", not [f for f in os.listdir(d) if "cut" in f or f.startswith(".part")], str(os.listdir(d)))
    k = socket.create_connection((ip, PORT))
    k.sendall(f"PUT /upload?name=huge HTTP/1.1\r\nHost: {ip}:{PORT}\r\nCookie: {cookie}\r\nContent-Length: 999999999999999\r\n\r\n".encode())
    k.settimeout(5)
    check("a file that does not fit is refused at once", b" 507 " in k.recv(200))
    k.close()
    for what, head in (("a huge size without the code", f"PUT /upload?name=x HTTP/1.1\r\nHost: {ip}:{PORT}\r\nContent-Length: 999999999999999\r\n\r\n"),
                       ("a size that is no number", f"PUT /upload HTTP/1.1\r\nHost: {ip}:{PORT}\r\nContent-Length: -5\r\n\r\n"),
                       ("two sizes", f"PUT /upload HTTP/1.1\r\nHost: {ip}:{PORT}\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n"),
                       ("an endless head", "GET / HTTP/1.1\r\nX: " + "a" * 40000)):
        k = socket.create_connection((ip, PORT))
        k.settimeout(8)
        try:
            k.sendall(head.encode())
            got = k.recv(200)
        except OSError:
            got = b""
        k.close()
        check(f"{what}: refused, still there", b" 20" not in got[:14] and p.poll() is None and go("GET", "/")[0] == 200, str(got[:40]))
    idle = [socket.create_connection((ip, PORT)) for _ in range(40)]
    time.sleep(12)
    check("40 silent connections are let go", go("GET", "/")[0] == 200)
    [k.close() for k in idle]
    k = socket.create_connection((ip, PORT))
    k.sendall(b"\x00\xff garbage\r\n\r\n")
    k.close()
    check("still there after garbage", go("GET", "/")[0] == 200)

    for _ in range(10):
        last = ask("POST", "/login", "code=000", **form)[0]
    check("ten wrong codes close the door, even to the right one", ask("POST", "/login", "code=" + code, **form)[0] == 429)
    check("... but not to who is already in", b"Send files" in go("GET", "/")[1])
    p.kill(); p.wait()
    p = run()
    time.sleep(1)
    check("the same code after a restart", open(top + "/code").read() == code and ask("POST", "/login", "code=" + code, **form)[0] == 303)
finally:
    p.kill()
    p.wait()
print(open(top + "/log").read())
print("in", top)
print(f"{len(bad)} failed" + (": " + "; ".join(bad) if bad else ""))
sys.exit(bool(bad))
