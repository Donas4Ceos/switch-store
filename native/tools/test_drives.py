"""End-to-end check of the download destinations. Started by test-drives.sh."""
import base64, ctypes, http.server, io, json, os, struct, subprocess, sys, threading, time, urllib.error, urllib.parse, urllib.request, zipfile, zlib
from pathlib import Path

B = Path(sys.argv[1])
MNT, DATA = B / "mnt", B / "data"
GAMES, UPD = DATA / "egl/roms", DATA / "egl/updates"
USB, EXT = MNT / "usb0", MNT / "ext1"
MB = 1 << 20


def rom(tag, mb=3):
    return b"PFS0" + tag.encode() + os.urandom(mb * MB)


def nsp(title, tag="x"):
    """A package as dumps make them: the ticket's name starts with the title id."""
    names = [f"{title.lower()}0000000000000010.cert", f"{title.lower()}0000000000000010.tik", "0" * 32 + ".nca"]
    s = b"".join(n.encode() + b"\0" for n in names)
    off = [0, len(names[0]) + 1, len(names[0]) + len(names[1]) + 2]
    return b"PFS0" + struct.pack("<III", 3, len(s), 0) + b"".join(struct.pack("<QQII", 0, 0, o, 0) for o in off) + s + tag.encode() * 4096


SSL = ctypes.CDLL("libcrypto.so.3")
for fn in ("EVP_CIPHER_CTX_new", "EVP_aes_128_xts", "EVP_aes_128_ctr", "EVP_aes_128_ecb"):
    getattr(SSL, fn).restype = ctypes.c_void_p


def aes(mode, key, data, iv=None):
    """Encrypts with the system's OpenSSL."""
    c, n = ctypes.c_void_p(SSL.EVP_CIPHER_CTX_new()), ctypes.c_int()
    out = ctypes.create_string_buffer(len(data) + 32)
    assert SSL.EVP_EncryptInit_ex(c, ctypes.c_void_p(getattr(SSL, "EVP_aes_128_" + mode)()), None, key, iv) == 1
    SSL.EVP_CIPHER_CTX_set_padding(c, 0)
    assert SSL.EVP_EncryptUpdate(c, out, ctypes.byref(n), data, len(data)) == 1 and n.value == len(data)
    SSL.EVP_CIPHER_CTX_free(c)
    return out.raw[:len(data)]


# made-up keys
HEADER_KEY, AREA_KEY, TITLE_KEK = bytes(range(32)), bytes(range(40, 56)), bytes(range(60, 76))
KEYS = f"header_key = {HEADER_KEY.hex()}\nkey_area_key_application_04={AREA_KEY.hex()}\ntitlekek_04 = {TITLE_KEK.hex()}\nbad\nheader_kek = zz\n"


def container(files, magic=b"PFS0"):
    entry = 0x40 if magic == b"HFS0" else 0x18
    names, table, data = b"", b"", b""
    for name, body in files:
        table += struct.pack("<QQI", len(data), len(body), len(names)).ljust(entry, b"\0")
        names += name.encode() + b"\0"
        data += body
    return magic + struct.pack("<III", len(files), len(names), 0) + table + names + data


def nca(kind, fs, romfs, rights=None, title_key=bytes(16)):
    """One encrypted NCA: kind 1 = meta, 2 = control."""
    start, skip = 0xC00, 0x200
    body = (bytes(skip) + fs).ljust(-(-(skip + len(fs)) // 0x200) * 0x200, b"\0")
    key = title_key if rights else bytes(range(80, 96))
    h = bytearray(0xC00)
    h[0x200:0x208] = b"NCA3" + bytes([0, kind, 2, 0])
    h[0x220] = 5
    if rights:
        h[0x230:0x240] = bytes.fromhex(rights)
    h[0x240:0x248] = struct.pack("<II", start // 0x200, (start + len(body)) // 0x200)
    h[0x320:0x330] = aes("ecb", AREA_KEY, key)
    f = bytearray(0x200)
    f[0:5] = bytes([2, 0, 0 if romfs else 1, 3 if romfs else 2, 3])
    if romfs:
        f[8:12], f[0x14:0x18] = b"IVFC", struct.pack("<I", 7)
        f[0x18 + 5 * 0x18:0x18 + 5 * 0x18 + 16] = struct.pack("<QQ", skip, len(fs))
    else:
        f[0x28:0x30] = struct.pack("<II", 0x1000, 2)
        f[0x40:0x50] = struct.pack("<QQ", skip, len(fs))
    f[0x140:0x148] = bytes(range(1, 9))
    h[0x400:0x600] = f
    enc = b"".join(aes("xts", HEADER_KEY, bytes(h[i * 0x200:i * 0x200 + 0x200]), i.to_bytes(16, "big")) for i in range(6))
    return enc + aes("ctr", key, body, bytes(range(8, 0, -1)) + (start >> 4).to_bytes(8, "big"))


def control(names, packed=False, **kw):
    langs = b"".join(n.ljust(0x200, b"\0") + b"Maker".ljust(0x100, b"\0") for n in names).ljust(0x3000, b"\0")
    nacp = bytearray(0x4000)
    if packed:
        z = zlib.compressobj(wbits=-15)
        raw = z.compress(langs) + z.flush()
        langs = struct.pack("<H", len(raw)) + raw
        nacp[0x3215] = 1
    nacp[:len(langs)] = langs
    icon = struct.pack("<IIQQII", 0, 0, 0, 4, 0xFFFFFFFF, 9) + b"icon_.dat\0\0\0"
    meta = icon + struct.pack("<IIQQII", 0, 0, 0x10, 0x4000, 0xFFFFFFFF, 12) + b"control.nacp"
    head = struct.pack("<10Q", 0x50, 0, 0, 0, 0, 0, 0, 0x50, len(meta), 0x100)
    return nca(2, (head + meta).ljust(0x100, b"\0") + bytes(16) + bytes(nacp), True, **kw)


def meta(name):
    return nca(1, container([(name + ".cnmt", b"x" * 32)]), False)


def sh(*c):
    subprocess.run(c, check=True)


def mount(p, mb=60):
    sh("mount", "-t", "tmpfs", "-o", f"size={mb}m", "tmpfs", str(p))


FILES = {"/one.nsp": rom("one"), "/two.nsp": rom("two"), "/patch.nsp": rom("patch"), "/slow.nsp": rom("slow", 8)}
z = io.BytesIO()
with zipfile.ZipFile(z, "w") as f:
    f.writestr("Pack/Base/Homebrew.nsp", FILES["/one.nsp"])
    f.writestr("Pack/Update/Homebrew update.nsp", FILES["/patch.nsp"])
NEWDLC = "DEMO [NEWDLC][0100A250097F1022][v0] SITE.COM.nsp"
BASE = "DEMO [0100A250097F0000][v0].nsp"
OLDDLC = "OLD [0100A25009701001][v0].nsp"
FILES["/dlc"] = rom("dlc")
FILES["/pack.zip"] = z.getvalue()
z = io.BytesIO()
with zipfile.ZipFile(z, "w") as f:
    f.writestr("Big.nsp", rom("big", 35))
FILES["/big.zip"] = z.getvalue()


class Web(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        data, start = FILES.get(self.path), 0
        if data is None:
            return self.send_error(404)
        if self.headers.get("Range"):
            start = int(self.headers["Range"].split("=")[1].split("-")[0])
        self.send_response(206 if start else 200)
        if start:
            self.send_header("Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}")
        self.send_header("Content-Length", str(len(data) - start))
        self.end_headers()
        try:
            for i in range(start, len(data), 256 * 1024):
                self.wfile.write(data[i:i + 256 * 1024])
                if "slow" in self.path:
                    time.sleep(0.1)
        except OSError:
            pass

    def log_message(self, *a):
        pass


def api(path, body=None):
    req = urllib.request.Request(f"http://127.0.0.1:34999{path}", json.dumps(body).encode() if body is not None else None)
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.load(r)
    except urllib.error.HTTPError as e:
        return e.code, json.load(e)


def start():
    p = subprocess.Popen([str(B / "switchd")], stderr=open(B / "asan.log", "a"), env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    for _ in range(100):
        try:
            api("/api/status")
            return p
        except OSError:
            time.sleep(0.1)
    sys.exit("service did not start: " + (B / "asan.log").read_text())


def job(wp, name, kind="game", wait=True, **kw):
    code, r = api("/api/download", {"wpId": wp, "title": f"T{wp}", "url": f"http://127.0.0.1:8099/{name}", "host": "direct",
                                    "kind": kind, "filename": name, **kw})
    if code != 200 or not wait:
        return r
    return finish(r["id"])


def finish(i):
    for _ in range(300):
        j = next(x for x in api("/api/jobs")[1]["jobs"] if x["id"] == i)
        if j["state"] in ("done", "failed", "cancelled"):
            return j
        time.sleep(0.1)
    sys.exit("job did not finish")


def check(name, ok, info=""):
    print(("ok   " if ok else "FAIL ") + name, "" if ok else info)
    if not ok:
        check.bad += 1


check.bad = 0

sh("ip", "link", "set", "lo", "up")
threading.Thread(target=http.server.ThreadingHTTPServer(("127.0.0.1", 8099), Web).serve_forever, daemon=True).start()
mount(USB)
mount(EXT)
# things the user already has on the USB drive: they must survive everything
mine = {USB / "private.rar": b"a", USB / "games/private.zip": b"b", USB / "games/Update/own [v65536].nsp": b"c", USB / "games/own.nsp": b"d"}
for p, c in mine.items():
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(c)
(USB / ".actionman").mkdir()
(USB / ".actionman/job7.part").write_bytes(b"old")
svc = start()

check("stale temporary file swept at start", not (USB / ".actionman/job7.part").exists())
c, d = api("/api/drives")
check("only connected drives listed", [x["key"] for x in d["drives"]] == ["data", "usb0", "ext1"], d)
check("console storage is the first default", d["default"] == "data")
check("free space reported", d["drives"][1]["free"] > 50 * MB, d)
check("unplugged default refused", api("/api/drives", {"default": "usb1"})[0] == 409)
check("made-up default refused", api("/api/drives", {"default": "../etc"})[0] == 400)
check("default saved", api("/api/drives", {"default": "usb0"})[1]["default"] == "usb0")

(USB / ".actionman/job1.part").write_bytes(b"PFS0" + b"\x00" * MB)
j = job(1, "one.nsp", drive="usb0")
check("leftover part is not resumed", j["state"] == "done" and (USB / "games/one.nsp").read_bytes() == FILES["/one.nsp"], j)
j = job(2, "pack.zip")
check("archive without a drive uses the default", j["state"] == "done" and (USB / "games/Homebrew.nsp").read_bytes() == FILES["/one.nsp"], j)
check("message names both folders", j["message"] == f"Saved in {USB}/games and {UPD}", j)
check("its update goes to console storage", (UPD / "Homebrew update.nsp").read_bytes() == FILES["/patch.nsp"])
check("user files on the USB drive survive an unpack", all(p.exists() for p in mine))
check("temporary folder is empty", not any((USB / ".actionman").iterdir()))
j = job(3, "two.nsp", drive="ext1")
check("M.2 download", j["state"] == "done" and (EXT / "eglantineps5/roms/two.nsp").exists() and "Game files" in j["message"], j)
j = job(4, "patch.nsp", kind="update", drive="usb0")
check("update ignores the chosen drive", j["state"] == "done" and (UPD / "patch.nsp").exists(), j)
j = job(5, "two.nsp", drive="data")
check("console storage still works", j["state"] == "done" and (GAMES / "two.nsp").exists(), j)
j = job(9, "dlc", kind="dlc", drive="usb0", filename=NEWDLC)
check("v0 DLC goes to updates", j["state"] == "done" and (UPD / NEWDLC).exists() and not (GAMES / NEWDLC).exists(), j)
check("message names the updates folder", j["message"] == f"Saved in {UPD}", j)
j = job(10, "dlc", drive="usb0", filename=BASE)
check("v0 base game stays a game", j["message"] == f"Saved in {USB}/games" and (USB / "games" / BASE).exists(), j)
for n, (kind, name, upd) in enumerate([("dlc", "Demo NEWDLC [v0].nsp", 1), ("game", "Demo Alpha [v0].nsp", 0),
                                       ("update", "Demo Beta [v0].nsp", 0), ("dlc", "Demo Gamma Base [v0].nsp", 0),
                                       ("dlc", "Demo Delta [0100A250097F0000][v0].nsp", 0), ("update", "Demo Eps.nsp", 1)]):
    j = job(20 + n, "dlc", kind=kind, drive="data", filename=name)
    check(f"{kind} button, {name}", j["message"] == f"Saved in {UPD if upd else GAMES}", j)
check("unknown drive refused", "unknown drive" in str(job(6, "one.nsp", drive="../../x")))
check("unplugged drive refused", "not connected" in str(job(6, "one.nsp", drive="usb1")))
j = job(6, "big.zip", drive="usb0")
check("archive that cannot be unpacked is refused early", j["state"] == "failed" and "space" in j["error"] and j["got"] < MB, j)

A1, A2, A3 = "Old name [0100C0DE00000000][v0].nsp", "New name [0100C0DE00000000][v0].nsp", "Third [0100C0DE00000000][v0].nsp"
job(40, "dlc", drive="data", filename=A1)
job(40, "dlc", kind="update", filename="U [0100C0DE00000800][v131072].nsp")
d = api("/api/drives?wp=40&kind=game")[1]
check("existing game is reported", [(x["name"], x["drive"]) for x in d["existing"]] == [(A1, "Console storage")] and d["canReplace"], d)
check("update and DLC are reported apart", len(api("/api/drives?wp=40&kind=update")[1]["existing"]) == 1 and not api("/api/drives?wp=40&kind=dlc")[1]["existing"])
check("nothing reported for a new title", api("/api/drives?wp=41&kind=game")[1]["existing"] == [])
(GAMES / "Mine [0100C0DE00000000][v0].nsp").write_bytes(b"x")
j = job(40, "dlc", drive="usb0", filename=A2)
check("without replace both stay", (GAMES / A1).exists() and (USB / "games" / A2).exists(), j)
kept = lambda: (GAMES / A1).exists() and (USB / "games" / A2).exists()
j = job(40, "gone.zip", drive="usb0", replace=True)
check("a dead link keeps the old files", j["state"] == "failed" and kept(), j)
FILES["/page.zip"] = b"<html><body>blocked</body></html>" * 40
j = job(40, "page.zip", drive="usb0", replace=True)
check("a web page instead of the file keeps the old files", j["state"] == "failed" and kept(), j)
j = job(40, "dlc", drive="usb0", filename=A3, replace=True)
check("replace deletes the old copies on every drive", "old file replaced" in j["message"] and (USB / "games" / A3).exists() and not (GAMES / A1).exists() and not (USB / "games" / A2).exists(), j)
check("replace keeps the update", (UPD / "U [0100C0DE00000800][v131072].nsp").exists())
check("replace also takes a copied file with the same title id", not (GAMES / "Mine [0100C0DE00000000][v0].nsp").exists())
j = job(40, "dlc", drive="usb0", filename=A3, replace=True)
check("replacing with the same name keeps the new file", (USB / "games" / A3).read_bytes() == FILES["/dlc"], j)
job(40, "dlc", kind="update", filename="U [0100C0DE00000800][v65536].nsp", replace=True)
check("a newer update is not replaced by an older one", (UPD / "U [0100C0DE00000800][v131072].nsp").exists())
job(40, "dlc", kind="update", filename="U [0100C0DE00000800][v196608].nsp", replace=True)
check("older updates are replaced", sorted(p.name for p in UPD.glob("U *")) == ["U [0100C0DE00000800][v196608].nsp"])
job(40, "dlc", kind="dlc", filename="D1 [0100C0DE00001001][v0].nsp")
job(40, "dlc", kind="dlc", filename="D2 [0100C0DE00001002][v0].nsp", replace=True)
check("a different DLC is not replaced", len(list(UPD.glob("D? *"))) == 2)
# files copied by hand (FTP), with names that say nothing
G, DL = "0100FACE00000000", "0100FACE00001001"
(USB / "games/juego1.nsp").write_bytes(nsp(G))
(UPD / "cosa.nsp").write_bytes(nsp(DL))
(GAMES / "weird.nsp").write_bytes(b"PFS0" + b"\xff" * 100)
(GAMES / "short.nsp").write_bytes(b"PF")
ids = {x["name"]: x["titleId"] for x in api("/api/library")[1]["files"]}
check("title id is read from inside a renamed file", ids["juego1.nsp"] == G.lower() and ids["cosa.nsp"] == DL.lower(), ids)
check("broken files have no title id", ids["weird.nsp"] == ids["short.nsp"] == "0" * 16, ids)
have = lambda wp, kind, id="0", title="": (lambda d: ([x["name"] for x in d["existing"]], d["canReplace"], d["byName"]))(api(f"/api/drives?wp={wp}&kind={kind}&id={id}&title={urllib.parse.quote(title)}")[1])
names = lambda: {x["name"]: x.get("title", "") for x in api("/api/library")[1]["files"]}
(UPD / f"Good Name [{G[:-3]}800][v65536].nsp").write_bytes(b"PFS0")
t = names()
check("a renamed file borrows the name of another file of the game", t["juego1.nsp"] == t["cosa.nsp"] == "Good Name", t)
check("a clear file name is left alone", not t[f"Good Name [{G[:-3]}800][v65536].nsp"] and not t["weird.nsp"], t)
(UPD / f"Good Name [{G[:-3]}800][v65536].nsp").unlink()
check("a copied game is found by title id", have(60, "game", G) == (["juego1.nsp"], True, False), have(60, "game", G))
check("a copied DLC is found by its full id only", have(60, "dlc", DL)[0] == ["cosa.nsp"] and have(60, "dlc", "0100FACE00001002")[0] == [])
(USB / "games/Pokemon Demo [0100FACF00000000][v0][US] SITE.COM.nsp").write_bytes(b"PFS0")
found = have(61, "game", title="Pok\u00e9mon\u2122 Demo Switch 2 NSP")
check("without an id the name only warns", found[0] == ["Pokemon Demo [0100FACF00000000][v0][US] SITE.COM.nsp"] and found[1:] == (False, True), found)
check("a similar name is another game", have(61, "game", title="Pokemon Demo 2")[0] == [], have(61, "game", title="Pokemon Demo 2"))
h = 2166136261
for c in b"juego1.nsp":
    h = (h ^ c) * 16777619 & 0xFFFFFFFF
(DATA / "egl/covers").mkdir()
(DATA / f"egl/covers/{h:08x}.name").write_text("Real Name")
check("the name EglantinePS5 read is used", have(62, "game", title="Real Name")[0] == ["juego1.nsp"], have(62, "game", title="Real Name"))
t = names()
check("Library shows the real name of file1 and of its DLC", t["juego1.nsp"] == t["cosa.nsp"] == "Real Name", t)
FILES["/new"] = nsp(G, "y")
j = job(61, "new", drive="usb0", filename="Pokemon Demo.nsp", replace=True)
check("a name match is never deleted", (USB / "games/Pokemon Demo [0100FACF00000000][v0][US] SITE.COM.nsp").exists(), j)
(USB / "games/Pokemon Demo.nsp").unlink()
j = job(60, "new", drive="data", filename=f"New [{G}][v0].nsp", replace=True)
check("the copied file is replaced by title id", j["state"] == "done" and not (USB / "games/juego1.nsp").exists() and (UPD / "cosa.nsp").exists(), j)
(USB / "games/Pokemon Demo [0100FACF00000000][v0][US] SITE.COM.nsp").unlink()

# names and ids read from inside, as an emulator does: no file name, no EglantinePS5
E = "0100beef00000000"
def put(where, name, data):
    (where / name).write_bytes(data)
inner = [("a.nca", control([b"", "Pok\u00e9mon\nDemo".encode()])), ("b.cnmt.nca", meta("Application_" + E))]
put(USB / "games", "file1.nsp", container(inner))
put(USB / "games", "file2.xci", (bytes(0x100) + b"HEAD" + bytes(0x2C) + struct.pack("<Q", 0x200)).ljust(0x200, b"\0")
    + container([("update", b""), ("secure", container([("c.nca", control([b"Card Game"])), ("d.cnmt.nca", meta("Application_0100beef10000000"))], b"HFS0"))], b"HFS0"))
RID, TKEY = "0100beef20000000" + "0" * 15 + "5", bytes(range(100, 116))
tik = (struct.pack("<I", 0x10004).ljust(0x180, b"\0") + aes("ecb", TITLE_KEK, TKEY)).ljust(0x2C0, b"\0")
put(USB / "games", "file3.nsp", container([("e.nca", control([b"Ticket Game"], True, rights=RID, title_key=TKEY)), (RID + ".tik", tik)]))
put(UPD, "file4.nsp", container([("f.nca", b"junk" * 1000), ("g.cnmt.nca", meta("AddOnContent_0100beef00001001"))]))
put(USB / "games", "file5.nsp", container([("h.nca", control([b"\xff\xfe\x01"]))]))
put(USB / "games", "file6.nsp", container(inner)[:3000])
lib2 = lambda: {x["name"]: (x["titleId"], x.get("title", "")) for x in api("/api/library")[1]["files"] if x["name"].startswith("file")}
got = lib2()
check("without prod.keys only the ticket says what it is", got["file1.nsp"] == ("0" * 16, "") and got["file3.nsp"] == ("0100beef20000000", ""), got)
(DATA / "egl/keys").mkdir(exist_ok=True)
(DATA / "egl/keys/prod.keys").write_text(KEYS)
got = lib2()
check("name and id of a renamed .nsp", got["file1.nsp"] == (E, "Pok\u00e9mon Demo"), got)
check("name and id of a renamed .xci", got["file2.xci"] == ("0100beef10000000", "Card Game"), got)
check("compressed names and ticket keys", got["file3.nsp"] == ("0100beef20000000", "Ticket Game"), got)
check("a renamed DLC without a ticket takes its game's name", got["file4.nsp"] == ("0100beef00001001", "Pok\u00e9mon Demo"), got)
check("damaged files keep their file name", got["file5.nsp"] == got["file6.nsp"] == ("0" * 16, ""), got)
found = have(70, "game", title="Pokemon Demo Switch NSP")
check("the notice uses the name inside the file", found == (["file1.nsp"], False, True), found)
for p in [*(USB / "games").glob("file?.*"), UPD / "file4.nsp"]:
    p.unlink()

# space: only fits when the old file goes first
room = int(next(x["free"] for x in api("/api/drives")[1]["drives"] if x["key"] == "usb0"))
F = ["F%d [0100F17000000000][v0].nsp" % i for i in range(4)]
FILES["/fit"], FILES["/huge"] = b"PFS0" + bytes(room - 4 * MB), b"PFS0" + bytes(room + 4 * MB)
job(50, "fit", drive="usb0", filename=F[0])
j = job(50, "huge", drive="usb0", filename=F[1], replace=True)
check("nothing is deleted when the new file cannot fit anyway", j["state"] == "failed" and (USB / "games" / F[0]).exists(), j)
j = job(50, "fit", drive="usb0", filename=F[2], replace=True)
check("the old file makes room for the new one", j["state"] == "done" and "old file replaced" in j["message"] and [p.name for p in (USB / "games").glob("F? *")] == [F[2]], j)
FILES["/bad.zip"] = b"PK\x03\x04" + b"x" * 5000
j = job(50, "bad.zip", drive="usb0", replace=True)
check("a broken archive says the old file is gone", j["state"] == "failed" and "old file was deleted" in j["error"] and not (USB / "games" / F[2]).exists(), j)
z = io.BytesIO()
with zipfile.ZipFile(z, "w") as f:
    f.writestr(F[3], FILES["/one.nsp"])
FILES["/f3.zip"] = z.getvalue()
job(50, "one.nsp", drive="data", filename=F[0])
j = job(50, "f3.zip", drive="usb0", replace=True)
check("an archive replaces the old game", j["state"] == "done" and (USB / "games" / F[3]).exists() and not (GAMES / F[0]).exists(), j)
job(40, "dlc", kind="update", filename="U [0100C0DE00000800][262144][UPD].nsp", replace=True)
check("a version without the v is understood", sorted(p.name for p in UPD.glob("U *")) == ["U [0100C0DE00000800][262144][UPD].nsp"])
check("replaced title is still installed", any(x["name"] == A3 for x in api("/api/library")[1]["files"]))

lib = {(x["dir"], x["name"]): x["drive"] for x in api("/api/library")[1]["files"]}
check("library lists every drive", lib.get(("usb0", "one.nsp")) == "USB drive 1" and ("ext1", "two.nsp") in lib and ("roms", "two.nsp") in lib, lib)
check("library says where internal games and updates are", lib.get(("roms", "two.nsp")) == "Console storage" and lib.get(("updates", "patch.nsp")) == "Console storage", lib)
check("library hides other files", not any("private" in n for _, n in lib))

# OdobGames ports: NSZ -> NSP conversion, RAR5 Store fast-path, mirror fallbacks, Library wpId
def make_nsz(plain, key, ctr):
    nca_hdr = b"NCA3" + bytes(0x4000 - 4)
    sec_entry = struct.pack("<QQQ", 0x4000, len(plain), 3) + bytes(8) + key + ctr
    # raw (uncompressed) single-segment zstd frame
    zhdr = b"\x28\xb5\x2f\xfd\xa0" + struct.pack("<I", len(plain))
    bhdr = (1 | (0 << 1) | (len(plain) << 3)).to_bytes(3, "little")
    ncz = nca_hdr + b"NCZSECTN" + struct.pack("<Q", 1) + sec_entry + zhdr + bhdr + plain
    return container([("0000000000000000.ncz", ncz)])

def make_expected_nsp(plain, key, ctr):
    nca_hdr = b"NCA3" + bytes(0x4000 - 4)
    iv = ctr[:8] + (0x4000 >> 4).to_bytes(8, "big")
    enc = aes("ctr", key, plain, iv)
    return container([("0000000000000000.nca", nca_hdr + enc)])

def rar5_vint(x):
    out = bytearray()
    while True:
        b = x & 0x7F
        x >>= 7
        if x:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)

def make_rar5_store(entries):
    import zlib
    buf = bytearray(b"Rar!\x1a\x07\x01\x00")
    for name, data in entries:
        nb = name.encode("utf-8")
        body = (rar5_vint(2) + rar5_vint(2) + rar5_vint(len(data))
                + rar5_vint(0) + rar5_vint(len(data)) + rar5_vint(0x20)
                + rar5_vint(0) + rar5_vint(0) + rar5_vint(len(nb)) + nb)
        hsz = rar5_vint(len(body))
        crc = zlib.crc32(hsz + body) & 0xFFFFFFFF
        buf += struct.pack("<I", crc) + hsz + body + data
    ebody = rar5_vint(5) + rar5_vint(0)
    ehsz = rar5_vint(len(ebody))
    buf += struct.pack("<I", zlib.crc32(ehsz + ebody) & 0xFFFFFFFF) + ehsz + ebody
    return bytes(buf)

NSZ_KEY, NSZ_CTR = bytes(range(16)), bytes(range(16, 32))
NSZ_PLAIN = b"HELLO-NSZ-DATA!!" * 64
NSZ_DATA = make_nsz(NSZ_PLAIN, NSZ_KEY, NSZ_CTR)
NSP_EXP = make_expected_nsp(NSZ_PLAIN, NSZ_KEY, NSZ_CTR)
FILES["/direct.nsz"] = NSZ_DATA
j = job(61, "direct.nsz", drive="usb0", filename="DirectGame [0100D00000000000][v0].nsz")
out_nsp = USB / "games" / j["savedName"]
check("direct .nsz converts to .nsp with CTR re-encryption",
      j["state"] == "done" and out_nsp.suffix == ".nsp" and out_nsp.exists() and not out_nsp.with_suffix(".nsz").exists() and out_nsp.read_bytes() == NSP_EXP, j)
z = io.BytesIO()
with zipfile.ZipFile(z, "w") as f:
    f.writestr("Pack/Archived [0100D00000001000][v0].nsz", NSZ_DATA)
FILES["/arcnsz.zip"] = z.getvalue()
j = job(62, "arcnsz.zip", drive="usb0")
arc_nsp = USB / "games/Archived [0100D00000001000][v0].nsp"
check("archived .nsz converts to .nsp and removes .nsz",
      j["state"] == "done" and arc_nsp.exists() and not arc_nsp.with_suffix(".nsz").exists() and arc_nsp.read_bytes() == NSP_EXP, j)

RB_NAME = "FastBase [0100FAFA00000000][v0].nsp"
RU_NAME = "FastUpd [0100FAFA00000800][v65536].nsp"
RB_DATA, RU_DATA = rom("rbase", 1), rom("rupd", 1)
FILES["/fast.rar"] = make_rar5_store([("Pack/Base/" + RB_NAME, RB_DATA), ("Pack/Update/" + RU_NAME, RU_DATA)])
j = job(63, "fast.rar", drive="usb0")
svc_log = (DATA / "switchstore/service.log").read_text(errors="replace")
check("RAR5 Store fast-path routes base and update",
      j["state"] == "done" and (USB / "games" / RB_NAME).read_bytes() == RB_DATA
      and (UPD / RU_NAME).read_bytes() == RU_DATA and "fast RAR5 Store path" in svc_log, j)

FILES["/fb.nsp"] = rom("fb", 1)
j = job(64, "missing.nsp", drive="usb0", filename="Fallback [0100FB0000000000][v0].nsp",
        fallbacks=[{"url": "http://127.0.0.1:8099/fb.nsp", "host": "direct", "filename": "FallbackOk [0100FB0000000000][v0].nsp"}])
check("download falls back to mirror when primary fails",
      j["state"] == "done" and j["savedName"] == "fb.nsp" and (USB / "games/fb.nsp").read_bytes() == FILES["/fb.nsp"], j)

check("other files cannot be deleted", api("/api/library/delete", {"dir": "usb0", "name": "private.zip"})[0] == 400)
check("path tricks refused", api("/api/library/delete", {"dir": "usb0", "name": "../private.rar"})[0] == 400)
check("alias of roms refused", api("/api/library/delete", {"dir": "data", "name": "two.nsp"})[0] == 400)

r = job(7, "slow.nsp", drive="usb0", wait=False)
check("the same download is not started twice", job(7, "slow.nsp", drive="ext1", wait=False)["id"] == r["id"])
api("/api/jobs/clear", {})
left = api("/api/jobs")[1]["jobs"]
check("clear keeps only the running download", [x["id"] for x in left] == [r["id"]] and left[0]["drive"] == "USB drive 1", left)
check("clear keeps the files", (USB / "games/one.nsp").exists() and (UPD / "patch.nsp").exists())
time.sleep(0.8)
sh("umount", "-l", str(USB))
j = finish(r["id"])
check("unplugging mid-download fails cleanly", j["state"] == "failed", j)
check("nothing written to the empty mount folder", not any(USB.iterdir()), list(USB.iterdir()))
check("default is kept but refused while unplugged", "not connected" in str(job(8, "one.nsp")) and api("/api/drives")[1]["default"] == "usb0")
before = api("/api/status")[1]["installed"]
check("delete on another drive", api("/api/library/delete", {"dir": "ext1", "name": "two.nsp"})[0] == 200)
check("games on the unplugged drive stay known", api("/api/status")[1]["installed"] == before - 1, (before, api("/api/status")[1]["installed"]))

svc.terminate(); svc.wait()
(GAMES / OLDDLC).write_bytes(b"x")
(DATA / "switchstore/catalog.tsv").write_text("SS6\t1\n1\t0\t0\t2026-12-01\tNSP\tone\tOne Game\t\t1\n")
mount(USB)
for p, c in mine.items():
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(c)
svc = start()
check("user files untouched after a restart", all(p.exists() and p.read_bytes() == c for p, c in mine.items()))
check("misplaced DLC is moved to updates at start", (UPD / OLDDLC).exists() and not (GAMES / OLDDLC).exists())
check("default survives a restart", api("/api/drives")[1]["default"] == "usb0")
check("library returns wpId for catalogued game",
      any(x["name"] == "one.nsp" and x.get("wpId") == 1 for x in api("/api/library")[1]["files"]))

# Keys & Firmware (OdobGames original functions + keys.conf, zero hardcoded URLs)
check("setup-urls.txt is no longer created", not (DATA / "switchstore/setup-urls.txt").exists())
kconf = DATA / "switchstore/keys.conf"
kconf_txt = kconf.read_text() if kconf.exists() else ""
check("keys.conf v1 template created automatically on first start",
      kconf.exists() and kconf_txt.startswith("# Action Man — Keys & Firmware configuration (v1)")
      and "# keys.zip" in kconf_txt and "# firmware" in kconf_txt, kconf_txt[:200])
c_k, r_k = api("/api/keys/fetch", {})
c_f, r_f = api("/api/firmware/fetch", {})
check("keys/fetch refuses when unconfigured", c_k == 409 and "keys.conf" in r_k.get("error", ""), (c_k, r_k))
check("firmware/fetch refuses when unconfigured", c_f == 409 and "keys.conf" in r_f.get("error", ""), (c_f, r_f))

PROD_BODY = b"header_key = " + b"aa" * 32 + b"\n"
TITLE_BODY = b"01000000000000000000000000000000 = " + b"bb" * 16 + b"\n"
FILES["/my_prod.keys"] = PROD_BODY
FILES["/my_title.keys"] = TITLE_BODY
fz = io.BytesIO()
with zipfile.ZipFile(fz, "w") as zf:
    zf.writestr("aaaa.nca", b"NCA1" + b"\x01" * 100)
    zf.writestr("bbbb.nca/00", b"NCA2" + b"\x02" * 100)
    zf.writestr("readme.txt", b"ignored")
FILES["/my_fw.zip"] = fz.getvalue()
kconf = DATA / "switchstore/keys.conf"
kconf.write_text(
    "prod.keys http://127.0.0.1:8099/my_prod.keys\n"
    "title.keys http://127.0.0.1:8099/my_title.keys\n"
    "firmware http://127.0.0.1:8099/my_fw.zip\n"
    "firmware_ver 19.0.1\n"
)
c_k, r_k = api("/api/keys/fetch", {})
check("keys/fetch accepted when configured", c_k == 200 and r_k.get("started") is True, (c_k, r_k))
for _ in range(100):
    ks = api("/api/keys")[1]
    if ks["state"] in ("done", "error"): break
    time.sleep(0.05)
kp, kt = DATA / "egl/keys/prod.keys", DATA / "egl/keys/title.keys"
ukp, ukt = DATA / "egl/user/keys/prod.keys", DATA / "egl/user/keys/title.keys"
check("keys/fetch saves prod.keys and title.keys",
      ks["state"] == "done" and ks["prod"] and ks["title"] and kp.read_bytes() == PROD_BODY and kt.read_bytes() == TITLE_BODY, ks)
check("keys/fetch syncs keys to EGL_USER_KEYS",
      ukp.exists() and ukt.exists() and ukp.read_bytes() == PROD_BODY and ukt.read_bytes() == TITLE_BODY, (ukp.exists(), ukt.exists()))

# merge_title_keys_files + parse_prod_keys_file anti-downgrade + JSON override
NEW_PROD_12 = b"header_key = " + b"aa" * 32 + b"\nmaster_key_12 = " + b"12" * 16 + b"\n"
OLD_PROD_05 = b"header_key = " + b"aa" * 32 + b"\nmaster_key_05 = " + b"05" * 16 + b"\n"
TITLE_BODY_2 = b"02000000000000000000000000000000 = " + b"dd" * 16 + b"\n"
FILES["/prod_old.keys"] = OLD_PROD_05
FILES["/title_2.keys"] = TITLE_BODY_2
kp.write_bytes(NEW_PROD_12)
c_k, r_k = api("/api/keys/fetch", {
    "force": True,
    "prodUrl": "http://127.0.0.1:8099/prod_old.keys",
    "titleUrl": "http://127.0.0.1:8099/title_2.keys",
})
check("keys/fetch accepts JSON input parameters", c_k == 200 and r_k.get("started") is True, (c_k, r_k))
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
merged_tk = kt.read_bytes()
check("keys/fetch keeps newer prod.keys (anti-downgrade)",
      ks["state"] == "done" and kp.read_bytes() == NEW_PROD_12 and ks.get("maxMasterKey") == 0x12, ks)
check("keys/fetch merges title.keys without losing existing entries",
      TITLE_BODY.strip() in merged_tk and TITLE_BODY_2.strip() in merged_tk and ks.get("titleKeyCount") == 2, (merged_tk, ks))

# keys.conf format ("<name> <url>")
kp.write_bytes(PROD_BODY)
FILES["/title_3.keys"] = b"03000000000000000000000000000000 = " + b"ee" * 16 + b"\n"
kconf.write_text("title.keys http://127.0.0.1:8099/title_3.keys\n")
c_k, r_k = api("/api/keys/fetch", {"force": True})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("keys.conf format merges title.keys entry",
      c_k == 200 and ks["state"] == "done" and ks.get("titleKeyCount") == 3, (c_k, ks))
kconf.write_text(
    "prod.keys http://127.0.0.1:8099/my_prod.keys\n"
    "title.keys http://127.0.0.1:8099/my_title.keys\n"
    "firmware http://127.0.0.1:8099/my_fw.zip\n"
    "firmware_ver 19.0.1\n"
)

fwdir = DATA / "egl/firmware"
fwdir.mkdir(parents=True, exist_ok=True)
(fwdir / "stale.nca").write_bytes(b"OLD")
c_f, r_f = api("/api/firmware/fetch", {})
check("firmware/fetch accepted when configured", c_f == 200 and r_f.get("started") is True, (c_f, r_f))
for _ in range(100):
    fs = api("/api/firmware")[1]
    if not fs.get("fetching") and fs["state"] in ("done", "error"): break
    time.sleep(0.05)
check("firmware/fetch extracts flattened .nca files",
      fs["state"] == "done" and fs["installed"] and fs["ncaCount"] == 2 and fs["version"] == "19.0.1"
      and (fwdir / "aaaa.nca").exists() and (fwdir / "bbbb.nca").exists() and not (fwdir / "readme.txt").exists()
      and not (DATA / "switchstore/downloads/firmware.zip.part").exists()
      and not (fwdir / "stale.nca").exists() and not (DATA / "egl/firmware.staging").exists(), fs)
lib_kf = api("/api/library")[1]
check("library exposes keys and firmware status",
      lib_kf.get("keys", {}).get("prod") and lib_kf.get("firmware", {}).get("ncaCount") == 2, (lib_kf.get("keys"), lib_kf.get("firmware")))

# Startup auto-download: keeps existing prod.keys, fetches only missing title.keys
svc.terminate(); svc.wait()
CUSTOM_PROD = b"header_key = " + b"cc" * 32 + b"\n"
kp.write_bytes(CUSTOM_PROD)
kt.unlink()
kconf_before = kconf.read_text()
svc = start()
kconf_after = kconf.read_text()
check("restart migrates legacy keys.conf cleanly to v1 format",
      kconf_after.startswith("# Action Man — Keys & Firmware configuration (v1)")
      and "\nprod.keys http://127.0.0.1:8099/my_prod.keys\n" in kconf_after
      and "\ntitle.keys http://127.0.0.1:8099/my_title.keys\n" in kconf_after
      and "\nfirmware http://127.0.0.1:8099/my_fw.zip\n" in kconf_after
      and "\nfirmware_ver 19.0.1\n" in kconf_after
      and "\n# keys.zip " in kconf_after
      and not (DATA / "switchstore/keys.conf.tmp").exists(),
      kconf_after)
# Second restart with (v1) header must never rewrite manual edits/comments
kconf_note = kconf_after + "# my custom note\n"
kconf.write_text(kconf_note)
svc.terminate(); svc.wait()
svc = start()
check("second restart leaves v1 keys.conf untouched (idempotent)",
      kconf.read_text() == kconf_note, kconf.read_text())
for _ in range(100):
    ks = api("/api/keys")[1]
    if kt.exists() and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("startup fetches missing title.keys and keeps existing prod.keys",
      kp.read_bytes() == CUSTOM_PROD and kt.exists() and kt.read_bytes() == TITLE_BODY, ks)

# Recursive keys ZIP extraction (zipUrl, prodUrl as ZIP, and keys.zip on startup)
PROD_13 = b"header_key = " + b"aa" * 32 + b"\nmaster_key_13 = " + b"13" * 16 + b"\n"
PROD_04 = b"header_key = " + b"aa" * 32 + b"\nmaster_key_04 = " + b"04" * 16 + b"\n"
TITLE_4 = b"04000000000000000000000000000000 = " + b"f4" * 16 + b"\n"
TITLE_5 = b"05000000000000000000000000000000 = " + b"f5" * 16 + b"\n"

kz1 = io.BytesIO()
with zipfile.ZipFile(kz1, "w") as zf:
    zf.writestr("__MACOSX/._prod.keys", b"JUNK" * 32)
    zf.writestr("Pack/readme.txt", b"ignored")
    zf.writestr("Pack/Sub/v19/prod.keys", PROD_13)
    zf.writestr("Other/Deep/TITLE.KEYS", TITLE_4)
FILES["/keys_bundle.zip"] = kz1.getvalue()

c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/keys_bundle.zip"})
check("keys/fetch accepts zipUrl parameter", c_k == 200 and r_k.get("started") is True, (c_k, r_k))
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
kdir = DATA / "egl/keys"
leftovers = [p.name for p in kdir.iterdir() if p.name.endswith((".tmp", ".part"))]
check("keys zip extracted recursively, merged, synced and cleaned",
      ks["state"] == "done" and kp.read_bytes() == PROD_13
      and TITLE_BODY.strip() in kt.read_bytes() and TITLE_4.strip() in kt.read_bytes()
      and ukp.read_bytes() == PROD_13 and ukt.read_bytes() == kt.read_bytes()
      and not leftovers, (ks, leftovers))

# Single ZIP URL passed directly via prodUrl (anti-downgrade preserved)
kconf.write_text("")
kz2 = io.BytesIO()
with zipfile.ZipFile(kz2, "w") as zf:
    zf.writestr("nested/prod.keys", PROD_04)
    zf.writestr("nested/title.keys", TITLE_5)
FILES["/keys_single.zip"] = kz2.getvalue()
c_k, r_k = api("/api/keys/fetch", {"force": True, "prodUrl": "http://127.0.0.1:8099/keys_single.zip"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("prodUrl as ZIP extracts title.keys and keeps newer prod.keys",
      c_k == 200 and ks["state"] == "done" and kp.read_bytes() == PROD_13 and TITLE_5.strip() in kt.read_bytes(), ks)

# keys.zip in keys.conf on startup: keeps existing prod.keys, extracts only missing title.keys
svc.terminate(); svc.wait()
kconf.write_text("keys.zip http://127.0.0.1:8099/keys_bundle.zip\n")
kp.write_bytes(CUSTOM_PROD)
kt.unlink()
svc = start()
for _ in range(100):
    ks = api("/api/keys")[1]
    if kt.exists() and not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("startup keys.zip extracts missing title.keys and keeps existing prod.keys",
      kp.read_bytes() == CUSTOM_PROD and kt.exists() and TITLE_4.strip() in kt.read_bytes(), ks)

# JSON manifest resolution ("links": [{"label": "DOWNLOAD", "href": "..."}])
FILES["/api_keys_manifest"] = json.dumps({
    "links": [
        {"label": "MIRROR", "href": "http://127.0.0.1:8099/missing.zip"},
        {"label": "DOWNLOAD", "href": "http://127.0.0.1:8099/keys_bundle.zip"},
    ]
}).encode()
FILES["/api_keys_nested"] = json.dumps({
    "ok": True,
    "latest": {
        "row": {
            "links": [
                {"label": "DOWNLOAD", "href": "http://127.0.0.1:8099/keys_bundle.zip"},
            ]
        }
    }
}).encode()
FILES["/api_keys_empty"] = json.dumps({
    "links": [
        {"label": "DOWNLOAD", "href": ""},
    ]
}).encode()

kconf.write_text("")
kt.unlink()
c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/api_keys_manifest"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
leftovers = [p.name for p in kdir.iterdir() if p.name.endswith((".tmp", ".part"))]
check("JSON manifest resolves DOWNLOAD href and extracts zip",
      c_k == 200 and ks["state"] == "done" and kp.read_bytes() == PROD_13
      and kt.exists() and TITLE_4.strip() in kt.read_bytes()
      and ukp.read_bytes() == PROD_13 and ukt.read_bytes() == kt.read_bytes()
      and not leftovers, (c_k, ks, leftovers))

kt.unlink()
c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/api_keys_nested"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("nested JSON manifest resolves DOWNLOAD href",
      c_k == 200 and ks["state"] == "done" and kt.exists() and TITLE_4.strip() in kt.read_bytes(), (c_k, ks))

prev_prod = kp.read_bytes()
prev_title = kt.read_bytes()
c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/api_keys_empty"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("empty JSON href fails cleanly without touching existing keys",
      c_k == 200 and ks["state"] == "error" and kp.read_bytes() == prev_prod and kt.read_bytes() == prev_title, (c_k, ks))

# Base64-encoded href (standard padded and URL-safe unpadded)
FILES["/api_keys_b64"] = json.dumps({
    "links": [
        {"label": "DOWNLOAD", "href": base64.b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode()},
    ]
}).encode()
FILES["/api_keys_b64url"] = json.dumps({
    "links": [
        {"label": "DOWNLOAD", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode().rstrip("=")},
    ]
}).encode()

kt.unlink()
c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/api_keys_b64"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("base64 JSON href decodes and extracts zip",
      c_k == 200 and ks["state"] == "done" and kt.exists() and TITLE_4.strip() in kt.read_bytes(), (c_k, ks))

kt.unlink()
c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/api_keys_b64url"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("url-safe unpadded base64 JSON href decodes and extracts zip",
      c_k == 200 and ks["state"] == "done" and kt.exists() and TITLE_4.strip() in kt.read_bytes(), (c_k, ks))

# Combined manifest format: first_row.text + labeled KEYS / FIRMWARE Base64 links
FILES["/api_dual_manifest"] = json.dumps({
    "available": True,
    "checked_at": "2026-12-21T03:09:30.947699",
    "changed": False,
    "first_row": {
        "text": "v23.5.0 (Latest) DOWNLOAD",
        "links": [
            {"label": "KEYS", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode().rstrip("=")},
            {"label": "FIRMWARE", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/my_fw.zip").decode().rstrip("=")},
        ],
    },
    "content_hash": "abc",
    "status_code": 200,
}).encode()
FILES["/api_keys_only_manifest"] = json.dumps({
    "first_row": {
        "text": "v23.5.0",
        "links": [
            {"label": "KEYS", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode().rstrip("=")},
            {"label": "FIRMWARE", "href": ""},
        ],
    }
}).encode()

kt.unlink()
c_k, r_k = api("/api/keys/fetch", {"force": True, "zipUrl": "http://127.0.0.1:8099/api_dual_manifest"})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
check("dual manifest resolves KEYS href and extracts keys",
      c_k == 200 and ks["state"] == "done" and kp.read_bytes() == PROD_13
      and kt.exists() and TITLE_4.strip() in kt.read_bytes(), (c_k, ks))

c_f, r_f = api("/api/firmware/fetch", {"url": "http://127.0.0.1:8099/api_dual_manifest"})
for _ in range(100):
    fs = api("/api/firmware")[1]
    if not fs.get("fetching") and fs["state"] in ("done", "error"): break
    time.sleep(0.05)
check("dual manifest resolves FIRMWARE href and detects version from text",
      c_f == 200 and fs["state"] == "done" and fs["ncaCount"] == 2
      and fs["version"] == "23.5.0" and (fwdir / "aaaa.nca").exists() and (fwdir / "bbbb.nca").exists(), (c_f, fs))

c_f, r_f = api("/api/firmware/fetch", {"url": "http://127.0.0.1:8099/api_keys_only_manifest"})
for _ in range(100):
    fs = api("/api/firmware")[1]
    if not fs.get("fetching") and fs["state"] in ("done", "error"): break
    time.sleep(0.05)
check("firmware fetch refuses to fall back to KEYS href and keeps existing NCAs",
      c_f == 200 and fs["state"] == "error" and fs["ncaCount"] == 2 and fs["version"] == "23.5.0", (c_f, fs))

# Manual deletion clears stale "done" status / message and firmware version
c_f, r_f = api("/api/firmware/fetch", {"url": "http://127.0.0.1:8099/api_dual_manifest"})
for _ in range(100):
    fs = api("/api/firmware")[1]
    if not fs.get("fetching") and fs["state"] in ("done", "error"): break
    time.sleep(0.05)
for p in (kp, kt, ukp, ukt, fwdir / "aaaa.nca", fwdir / "bbbb.nca"):
    if p.exists(): p.unlink()
ks_del = api("/api/keys")[1]
fs_del = api("/api/firmware")[1]
check("manual deletion clears stale keys and firmware status",
      ks_del["state"] == "idle" and ks_del["message"] == ""
      and fs_del["state"] == "idle" and fs_del["message"] == "" and fs_del["version"] == "", (ks_del, fs_del))

# Remote update detection + up-to-date guard + force re-download
FILES["/api_dual_manifest"] = json.dumps({
    "available": True,
    "first_row": {
        "text": "v23.5.0 (Latest) DOWNLOAD",
        "links": [
            {"label": "KEYS", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode().rstrip("=")},
            {"label": "FIRMWARE", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/my_fw.zip").decode().rstrip("=")},
        ],
    },
    "content_hash": "h1",
    "status_code": 200,
}).encode()
kconf.write_text(
    "keys.zip http://127.0.0.1:8099/api_dual_manifest\n"
    "firmware http://127.0.0.1:8099/api_dual_manifest\n"
)
api("/api/keys/fetch", {"force": True})
for _ in range(100):
    ks = api("/api/keys")[1]
    if not ks.get("fetching") and ks["state"] in ("done", "error"): break
    time.sleep(0.05)
api("/api/firmware/fetch", {"force": True})
for _ in range(100):
    fs = api("/api/firmware")[1]
    if not fs.get("fetching") and fs["state"] in ("done", "error"): break
    time.sleep(0.05)

api("/api/setup/check", {"force": True})
for _ in range(100):
    ks = api("/api/keys")[1]
    fs = api("/api/firmware")[1]
    if not ks.get("checking") and not fs.get("checking"): break
    time.sleep(0.05)
check("setup/check marks identical remote manifest as upToDate",
      ks.get("upToDate") and not ks.get("updateAvailable")
      and fs.get("upToDate") and not fs.get("updateAvailable"), (ks, fs))

c_nf, r_nf = api("/api/firmware/fetch", {"force": False})
check("firmware/fetch with force=false skips when upToDate",
      c_nf == 200 and r_nf.get("started") is False and r_nf.get("upToDate") is True, (c_nf, r_nf))

FILES["/api_dual_manifest"] = json.dumps({
    "available": True,
    "first_row": {
        "text": "v24.0.0 (Latest) DOWNLOAD",
        "links": [
            {"label": "KEYS", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode().rstrip("=")},
            {"label": "FIRMWARE", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/my_fw.zip").decode().rstrip("=")},
        ],
    },
    "content_hash": "h2",
    "status_code": 200,
}).encode()
api("/api/setup/check", {"force": True})
for _ in range(100):
    ks = api("/api/keys")[1]
    fs = api("/api/firmware")[1]
    if not ks.get("checking") and not fs.get("checking"): break
    time.sleep(0.05)
check("setup/check detects newer remote manifest version",
      ks.get("updateAvailable") and not ks.get("upToDate") and ks.get("remoteVersion") == "24.0.0"
      and fs.get("updateAvailable") and not fs.get("upToDate") and fs.get("remoteVersion") == "24.0.0", (ks, fs))

api("/api/firmware/fetch", {"force": False})
for _ in range(100):
    fs = api("/api/firmware")[1]
    if not fs.get("fetching") and fs["state"] in ("done", "error"): break
    time.sleep(0.05)
check("firmware update clears updateAvailable and records new version",
      fs["state"] == "done" and fs["version"] == "24.0.0" and fs.get("upToDate") and not fs.get("updateAvailable"), fs)

# GET /api/library?check=force bypasses the 5-min cache; plain /api/library does not trigger a remote check
FILES["/api_dual_manifest"] = json.dumps({
    "available": True,
    "first_row": {
        "text": "v24.1.0 (Latest) DOWNLOAD",
        "links": [
            {"label": "KEYS", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/keys_bundle.zip").decode().rstrip("=")},
            {"label": "FIRMWARE", "href": base64.urlsafe_b64encode(b"http://127.0.0.1:8099/my_fw.zip").decode().rstrip("=")},
        ],
    },
    "content_hash": "h3",
    "status_code": 200,
}).encode()
lib_plain = api("/api/library")[1]
check("plain /api/library does not trigger remote check",
      lib_plain.get("firmware", {}).get("remoteVersion") == "24.0.0"
      and not lib_plain.get("firmware", {}).get("checking"), lib_plain.get("firmware"))
api("/api/library?check=force")
for _ in range(100):
    ks = api("/api/keys")[1]
    fs = api("/api/firmware")[1]
    if not ks.get("checking") and not fs.get("checking") and fs.get("remoteVersion") == "24.1.0": break
    time.sleep(0.05)
check("library?check=force bypasses cache and detects v24.1.0 immediately",
      ks.get("remoteVersion") == "24.1.0" and ks.get("updateAvailable")
      and fs.get("remoteVersion") == "24.1.0" and fs.get("updateAvailable"), (ks, fs))

svc.terminate(); svc.wait()
asan = (B / "asan.log").read_text()
check("no memory errors", "ERROR: AddressSanitizer" not in asan and "runtime error" not in asan, asan[:1500])
print("\n" + ("ALL OK" if not check.bad else f"{check.bad} FAILED"), "- log:", DATA / "switchstore/service.log")
sys.exit(bool(check.bad))
