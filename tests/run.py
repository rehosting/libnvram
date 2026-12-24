#!/usr/bin/env python3
"""
Tests for the library, run on every ABI that penguin builds it for, with glibc,
musl and uClibc where there is a public build of them. QEMU user mode runs them,
except those for the machine's own ABI, which run directly.

    tests/run.py                        everything, compared with expected-failures.txt
    tests/run.py -c 'mipsel-*'          only some configurations
    tests/run.py -t 'getall/*' -v       only some tests; show every result
    tests/run.py --src DIR --expect F   another version of the library
    tests/run.py --list                 the configurations

A test fails if the library doesn't do what the program needs. A failure that is
known is listed in expected-failures.txt. The run fails if a test fails and isn't
listed, or is listed and passes.

Needs Linux with user namespaces, clang and lld 20, make, and qemu-user 8 or later
(static, or from Nix). CLANG, LLD and QEMU_DIR say where they are. The first run
downloads about 3 GB of toolchains and keeps the 900 MB it needs of them in
LIBNVRAM_TEST_CACHE (default ~/.cache/libnvram-tests).
"""
import argparse
import collections
import concurrent.futures
import ctypes
import fnmatch
import glob
import hashlib
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
CACHE = os.path.expanduser(os.environ.get("LIBNVRAM_TEST_CACHE", "~/.cache/libnvram-tests"))
STORE = "/igloo/libnvram_tmpfs"

Abi = collections.namedtuple("Abi", "target config headers qemu flags")

# The same targets and flags as in penguin's abi_info.py. That has 22 architecture/ABI
# pairs; the three that are the same code under another architecture's name are left
# out here: aarch64's two 32-bit ABIs and powerpc64's.
ABIS = {
    "armel": Abi("armv5-linux-musleabi", "ARM", "arm", "arm", []),
    "armhf": Abi("armv7-linux-musleabi", "ARM", "arm", "arm", ["-mfloat-abi=hard"]),
    "aarch64": Abi("aarch64-linux-musl", "AARCH64", "aarch64", "aarch64", []),
    "ppc": Abi("powerpc-linux-musl", "PPC", "powerpc", "ppc", []),
    "ppc64": Abi("powerpc64-linux-musl", "PPC64", "powerpc64", "ppc64", []),
    "ppcle": Abi("powerpcle-linux-musl", "PPC64LE", "powerpc", None, []),  # QEMU has no user mode for it
    "ppc64le": Abi("powerpc64le-linux-musl", "PPC64LE", "powerpc64", "ppc64le", []),
    "riscv64": Abi("riscv64-linux-musl", "RISCV64", "riscv64", "riscv64", []),
    "mipsel": Abi("mipsel-linux-musl", "MIPS", "mips", "mipsel", ["-mabi=32"]),
    "mipseb": Abi("mips-linux-musl", "MIPS", "mips", "mips", ["-mabi=32"]),
    "mips64el_o32": Abi("mips64el-linux-musl", "MIPS", "mips", "mipsel", ["-mabi=32"]),
    "mips64eb_o32": Abi("mips64-linux-musl", "MIPS", "mips", "mips", ["-mabi=32"]),
    "mips64el_n32": Abi("mips64el-linux-musl", "MIPS", "mipsn32", "mipsn32el", ["-mabi=n32"]),
    "mips64eb_n32": Abi("mips64-linux-musl", "MIPS", "mipsn32", "mipsn32", ["-mabi=n32"]),
    "mips64el_n64": Abi("mips64el-linux-musl", "MIPS", "mips64", "mips64el", ["-mabi=64"]),
    "mips64eb_n64": Abi("mips64-linux-musl", "MIPS", "mips64", "mips64", ["-mabi=64"]),
    "x86_64": Abi("x86_64-unknown-linux-musl", "X86_64", "x86_64", "x86_64", []),
    "i386": Abi("i386-unknown-linux-musl", "I386", "i386", "i386", ["-fPIC"]),
    "loongarch64": Abi("loongarch64-unknown-linux-musl", "LOONGARCH64", "loongarch64", "loongarch64", []),
}

log = lambda *a: print(*a, file=sys.stderr, flush=True)


def die(msg):
    sys.exit(f"run.py: {msg}")


def run(cmd, **kw):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **kw)
    if p.returncode:
        raise Exception(f"{' '.join(cmd)[:3000]}\n{p.stdout[-3000:]}")
    return p.stdout


def tool(env, *names):
    for n in ([os.environ[env]] if os.environ.get(env) else names):
        if shutil.which(n):
            return os.path.realpath(shutil.which(n))
    die(f"no {names[0]} found; set {env}")


# --- Downloads ---------------------------------------------------------------

def sources():
    """{(abi, libc) or name: [(url, sha256)]} from toolchains.txt"""
    out = collections.OrderedDict()
    for line in open(f"{HERE}/toolchains.txt"):
        f = line.split("#")[0].split()
        if f:
            out.setdefault(f[0], []).append((f[1], f[2]))
    return out


class Hashing(io.RawIOBase):
    def __init__(self, f):
        self.f, self.sha = f, hashlib.sha256()

    def readable(self):
        return True

    def readinto(self, b):
        data = self.f.read(len(b))
        self.sha.update(data)
        b[:len(data)] = data
        return len(data)


def download(url, want, handle):
    """handle(stream) as the file arrives, so that it's never stored whole."""
    for attempt in range(4):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "libnvram-tests"})
            with urllib.request.urlopen(req, timeout=60) as r:
                raw = Hashing(r)
                buf = io.BufferedReader(raw, 1 << 20)
                handle(buf)
                while buf.read(1 << 20):
                    pass
            if raw.sha.hexdigest() != want:
                die(f"{url}: sha256 is {raw.sha.hexdigest()}, not {want}")
            return
        except (OSError, tarfile.TarError, EOFError) as e:
            log(f"{url}: {e!r}, trying again")
            time.sleep(5 * (attempt + 1))
    die(f"can't download {url}")


WANTED = re.compile(
    r"(?:^|/)(?:sysroot/|usr/[a-z0-9_]+-linux-gnu[a-z0-9]*/|sysroot$)"
    r"(?P<path>(?:usr/)?(?:include/.*|lib[0-9a-z]*(?:/(?:ld[-.0-9a-zA-Z_]*|crt[1in]\.o|"
    r"(?:lib)?(?:c|pthread|dl|gcc_s|uClibc|uclibc)(?:[-.0-9]*so[.0-9]*|_nonshared\.a)))?))$"
    r"|/lib/gcc/[^/]*/[^/]*/(?P<gcc>libgcc\.a)$")


def extract(stream, dest, mode="r|*"):
    with tarfile.open(fileobj=stream, mode=mode) as tar:
        for m in tar:
            found = WANTED.search(m.name)
            if not found or not (m.isreg() or m.issym() or m.islnk()):
                continue
            path = os.path.join(dest, found["path"] or found["gcc"])
            if os.path.lexists(path):
                continue
            os.makedirs(os.path.dirname(path), exist_ok=True)
            if m.issym():
                os.symlink(m.linkname, path)
            elif m.islnk():
                link = WANTED.search(m.linkname)
                os.link(os.path.join(dest, link["path"]), path)
            else:
                with open(path, "wb") as f:
                    shutil.copyfileobj(tar.extractfile(m), f)


def extract_deb(stream, dest):
    data = stream.read()
    pos = 8
    while pos < len(data):
        name, size = data[pos:pos + 16].decode().strip(), int(data[pos + 48:pos + 58])
        if name.startswith("data.tar"):
            extract(io.BytesIO(data[pos + 60:pos + 60 + size]), dest)
        pos += 60 + size + size % 2


def cached(name, make):
    path = os.path.join(CACHE, name)
    if not os.path.exists(path):
        os.makedirs(CACHE, exist_ok=True)
        tmp = tempfile.mkdtemp(prefix=name + ".tmp", dir=CACHE)
        try:
            make(tmp)
            os.rename(tmp, path)
        except BaseException:
            shutil.rmtree(tmp, ignore_errors=True)
            raise
    return path


def key(srcs):
    return hashlib.sha256(repr(srcs).encode()).hexdigest()[:12]


def get_source(name):
    """An unpacked source tarball."""
    (url, sha), = sources()[name]

    def make(dest):
        def handle(s):
            with tarfile.open(fileobj=s, mode="r|*") as tar:
                for m in tar:
                    m.name = m.name.partition("/")[2]
                    if m.name and ".." not in m.name.split("/") and (m.isreg() or m.isdir()):
                        tar.extract(m, dest)
        download(url, sha, handle)
    return cached(f"{name}-{sha[:12]}", make)


def musl_headers(arch):
    src = get_source("musl")

    def make(dest):
        with tempfile.TemporaryDirectory(dir=CACHE) as t:
            shutil.copytree(src, t + "/m")
            run(["make", "-C", t + "/m", f"ARCH={arch}", f"DESTDIR={dest}", "prefix=", "install-headers"])
    return cached(f"headers-{os.path.basename(src)}-{arch}", make) + "/include"


def built_musl(abi):
    """musl for an ABI that nobody publishes a build of."""
    src, rt = get_source("musl"), get_source("compiler-rt")
    a = ABIS[abi]
    cc = [CLANG, f"--target={a.target}", *a.flags, "-fuse-ld=lld", "-Wno-unused-command-line-argument"]

    def make(dest):
        with tempfile.TemporaryDirectory(dir=CACHE) as t:
            shutil.copytree(src, t + "/m")
            os.makedirs(dest + "/builtins")
            headers = musl_headers(a.headers)
            for c in glob.glob(rt + "/lib/builtins/*.c"):
                # Some are for other architectures and don't compile: not needed then.
                subprocess.run([*cc, "-O2", "-fPIC", "-nostdinc", "-isystem", RESOURCE, "-isystem", headers,
                                "-c", c, "-o", f"{dest}/builtins/{os.path.basename(c)[:-2]}.o"],
                               stderr=subprocess.DEVNULL)
            builtins = ["-Wl,--start-lib", *sorted(glob.glob(dest + "/builtins/*.o")), "-Wl,--end-lib"]
            env = dict(os.environ, CC=" ".join(cc), LIBCC=" ".join(builtins), AR="false", RANLIB="false")
            run(["./configure", f"--target={a.target}", "--prefix=/usr", "--syslibdir=/lib", "--disable-static"],
                cwd=t + "/m", env=env)
            run(["make", "-j4", "lib/libc.so", "lib/crt1.o", "lib/crti.o", "lib/crtn.o"], cwd=t + "/m", env=env)
            run(["make", f"DESTDIR={dest}", "install-headers"], cwd=t + "/m", env=env)
            os.makedirs(dest + "/usr/lib")
            os.makedirs(dest + "/lib")
            for f in ("libc.so", "crt1.o", "crti.o", "crtn.o"):
                shutil.copy(f"{t}/m/lib/{f}", dest + "/usr/lib/")
            name = re.search(r"/lib/(ld-musl-\S+)", run(["make", "-n", "DESTDIR=/x", "install-libs"],
                                                       cwd=t + "/m", env=env))[1]
            os.symlink("/usr/lib/libc.so", f"{dest}/lib/{name}")
    return cached(f"musl-{abi}-{key([src, rt, a])}", make)


def sysroot(config):
    abi, libc = config.split("-")
    srcs = sources()[config]
    if srcs[0][0] == "none":
        return None
    if srcs[0][0] == "build":
        return built_musl(abi)
    if srcs[0][0] == "same-as":
        return sysroot(srcs[0][1])

    def make(dest):
        for url, sha in srcs:
            download(url, sha, lambda s: (extract_deb if url.endswith(".deb") else extract)(s, dest))
    return cached(f"{config}-{key(srcs)}", make)


# --- ELF ---------------------------------------------------------------------

class Elf:
    """Just enough to read, and take names out of, a library's dynamic symbol table."""

    def __init__(self, path):
        self.data = bytearray(open(path, "rb").read())
        d = self.data
        self.e = "<" if d[5] == 1 else ">"
        self.w64 = d[4] == 2
        shoff, = self.get("Q" if self.w64 else "I", 40 if self.w64 else 32)
        size, num = self.get("HH", 58 if self.w64 else 46)
        self.symbols = []
        sections = [self.get("IIQQQQIIQQ" if self.w64 else "IIIIIIIIII", shoff + i * size) for i in range(num)]
        for s in sections:
            if s[1] == 11:  # SHT_DYNSYM
                strings = sections[s[6]][4]
                for off in range(s[4], s[4] + s[5], s[9]):
                    if self.w64:
                        name, info, _, shndx, value, _ = self.get("IBBHQQ", off)
                    else:
                        name, value, _, info, _, shndx = self.get("IIIBBH", off)
                    end = d.index(0, strings + name)
                    self.symbols.append((d[strings + name:end].decode(), info >> 4, shndx, off))

    def get(self, fmt, off):
        return struct.unpack_from(self.e + fmt, self.data, off)

    def defined(self):
        return {n for n, bind, shndx, _ in self.symbols if n and bind and shndx}

    def imported(self):
        return {n for n, bind, shndx, _ in self.symbols if n and bind and not shndx}

    def remove(self, names):
        """Make lookups skip these definitions, as if the library didn't have them."""
        for n, _, shndx, off in self.symbols:
            if n in names and shndx:
                value, sec = (off + 8, off + 6) if self.w64 else (off + 4, off + 14)
                struct.pack_into(self.e + ("Q" if self.w64 else "I"), self.data, value, 0)
                struct.pack_into(self.e + "H", self.data, sec, 0)


# --- Building and running ----------------------------------------------------

def aliases():
    return [line.split() for line in open(f"{HERE}/aliases.txt") if line.strip() and line[0] != "#"]


def build_library(abi, src, out):
    """The same command as in penguin's nvram2.py."""
    a = ABIS[abi]
    run([CLANG, "-fuse-ld=lld", "-Oz", "-shared", "-nostdlib", "-nostdinc", "-fPIC",
         *([] if "mips" in abi else ["-Wl,--hash-style=both"]), *a.flags, "-target", a.target,
         "-isystem", musl_headers(a.headers), f"-DCONFIG_{a.config}=1", "-iquote", src, f"{src}/nvram.c",
         "-o", out, "-Wl," + ",".join(f"--defsym={n}={f}" for n, f in aliases())])


def generate(gen):
    """C that defines, and that takes the address of, every name in aliases.txt."""
    names = [n for n, _ in aliases()]
    with open(f"{gen}/vendor_names.c", "w") as f:
        f.write("extern __attribute__((visibility(\"hidden\"))) int vendor_called;\n")
        for n in names:
            f.write(f"static long v_{n}(void) {{ vendor_called = 1; return -77; }}\n"
                    f"long {n}(void) __attribute__((alias(\"v_{n}\")));\n")
        f.write("void *vendor_pointers[] = {" + ",".join(f"v_{n}" for n in names) + "};\n")
    with open(f"{gen}/used_names.c", "w") as f:
        f.write("".join(f"extern long {n}(void);\n" for n in names))
        f.write("void *used_pointers[] = {" + ",".join(names) + ",0};\n")
        f.write("const char *used_names[] = {" + ",".join(f'"{n}"' for n in names) + "};\n")


def build_programs(config, root, gen):
    abi, libc = config.split("-")
    a, sr, t = ABIS[abi], sysroot(config), root + "/t"
    target = a.target if libc != "glibc" else a.target.replace("musl", "gnu")
    libdirs = [d for d in ("lib", "lib64", "lib32", "usr/lib", "usr/lib64", "usr/lib32") if os.path.isdir(f"{sr}/{d}")]
    crt = next(f"{sr}/{d}" for d in reversed(libdirs) if os.path.exists(f"{sr}/{d}/crt1.o"))
    rt = glob.glob(sr + "/libgcc.a") or ["-Wl,--start-lib", *glob.glob(sr + "/builtins/*.o"), "-Wl,--end-lib"]
    pthread = any(os.path.exists(f"{sr}/{d}/libpthread.so") for d in libdirs)
    # Debian's cross packages have their own path in libc.so, a linker script.
    script = f"{crt}/libc.so"
    if open(script, "rb").read(4) != b"\x7fELF":
        text = re.sub(r"/usr/[a-z0-9_]+-linux-gnu[a-z0-9]*/", "/", open(script).read())
        if text != open(script).read():
            open(script, "w").write(text)
    interp = [f for d in libdirs for f in sorted(glob.glob(f"{sr}/{d}/ld*.so*")) if not f.endswith("ld.so.conf")]
    interp = next((f for f in interp if re.search(r"ld(64)?(-linux|-musl|-uClibc|64-uClibc|\.so\.1|64\.so)[^/]*\.so\.?[0-9]*$|ld(64)?\.so\.[12]$", f)), None)
    if not interp:
        raise Exception(f"no dynamic loader in {sr}")
    inc = ["-nostdinc", "-isystem", RESOURCE, "-isystem", f"{sr}/usr/include" if os.path.isdir(f"{sr}/usr/include") else f"{sr}/include"]
    cc = [CLANG, f"--target={target}", *a.flags, "-fuse-ld=lld", "-O1", "-g0", "-w", f"--sysroot={sr}", "-nostdlib",
          "-fno-stack-protector", *inc]
    if abi == "ppc":
        cc.append("-msecure-plt")  # clang's other way to call through the PLT doesn't work with lld
    # MIPS glibc objects before 2.37 ask for an executable stack
    link = [*(f"-L{sr}/{d}" for d in libdirs), "-Wl,--allow-shlib-undefined", "-Wl,-z,execstack", "-Wl,--allow-multiple-definition",
            *([] if "mips" in abi else ["-Wl,--hash-style=both"])]
    crt_first = [f for f in (f"{crt}/crt1.o", f"{crt}/crti.o") if os.path.exists(f)]  # not every libc has crti.o
    crt_last = [f for f in (f"{crt}/crtn.o",) if os.path.exists(f)]
    # The firmware's NVRAM library, twice, and a library that uses it without saying so.
    shared = [*cc, "-shared", "-fPIC", *link]
    run([*shared, f"{gen}/vendor_names.c", f"{HERE}/vendor.c", "-o", f"{t}/libnvram.so",
         "-Wl,-soname,libnvram.so,-z,now"])
    run([*shared, f"{gen}/vendor_names.c", f"{HERE}/vendor.c", "-o", f"{t}/libnvram2.so",
         "-Wl,-soname,libnvram2.so"])
    run([*shared, f"{gen}/used_names.c", f"{HERE}/user.c", "-o", f"{t}/libuser.so",
         "-Wl,-soname,libuser.so"])
    for prog, libs in (("cases", ["-luser", "-lnvram", "-lnvram2"] + ["-lpthread"] * pthread), ("tiny", ["-lnvram"])):
        run([*cc, "-no-pie", *crt_first, f"{HERE}/{prog}.c", f"-L{t}", *link,
             "-Wl,--no-as-needed", *libs, *rt, "-lc", *rt, *crt_last,
             f"-Wl,--dynamic-linker=/lib/{os.path.basename(interp)}", "-o", f"{t}/{prog}"])
    # The guest's /lib: every loader and library in one directory, with links followed.
    os.makedirs(root + "/lib")
    for d in libdirs:
        for f in glob.glob(f"{sr}/{d}/*.so*"):
            real = os.path.realpath(f)
            if os.path.islink(f) and not real.startswith(os.path.realpath(sr)):
                real = sr + os.readlink(f)
            dst = f"{root}/lib/{os.path.basename(f)}"
            if open(real, "rb").read(4) == b"\x7fELF" and not os.path.exists(dst):
                shutil.copy(real, dst)


# Functions and data that some firmware's libc doesn't have, and what the library
# would import if it used them.
CUTS = {
    "cut/rarely_used": ["syscall", "setlinebuf", "strtok", "strtok_r"],
    "cut/stdio": ["fopen", "fgets", "fread", "fwrite", "fseek", "rewind", "ferror"],
    "cut/directories": ["opendir", "readdir", "closedir"],
    "cut/strings": ["strncat", "strncpy", "strndup", "strncmp"],
    "cut/environ": ["environ"],
    "cut/formats": ["vsnprintf", "vsscanf"],
}

RUNNER = r"""
set -e
r=$1; qemu=$2; bind=$3; shift 3
mount -t tmpfs tmpfs "$r$STORE"
printf early > "$r$STORE/ctor_key"
mount -t proc proc "$r/proc"
mount --rbind /dev "$r/dev"
[ -z "$bind" ] || mount --rbind "$bind" "$r$bind"
[ -n "$bind$native" ] || { : > "$r/qemu"; mount --bind "$qemu" "$r/qemu"; qemu=/qemu; }
[ -z "$native" ] || { "$qemu" -c "$native" "$r" "$@" || exit $?; exit 0; }
chroot "$r" "$qemu" "$@" || exit $?
exit 0
"""

# The machine's own ABI runs without QEMU, which leaves alone some registers that a
# real system call overwrites. This takes the same arguments as QEMU.
NATIVE = """
import os, sys
root, args, env = sys.argv[1], sys.argv[2:], {}
while args[0] == "-E":
    k, v = args[1].split("=", 1)
    env[k] = v
    args = args[2:]
os.chroot(root)
os.chdir("/")
os.execve(args[0], args, env)
"""


NO_SYNC = "--no-sync"


def without_sync(cmd):
    """Run cmd with sync() doing nothing: nvram_commit calls it, and it would write
    out everything on this machine, which can take minutes."""
    libc = ctypes.CDLL(None, use_errno=True)
    number = {"x86_64": 162, "aarch64": 81}.get(os.uname().machine)
    code = b"".join(struct.pack("HBBI", *i) for i in [
        (0x20, 0, 0, 0),                 # load the system call's number
        (0x15, 0, 1, number or 0xffff),  # if it isn't sync, skip the next one
        (0x06, 0, 0, 0x00050000),        # return an error, of 0
        (0x06, 0, 0, 0x7fff0000)])       # allow it
    buf = ctypes.create_string_buffer(code)
    prog = ctypes.create_string_buffer(struct.pack("HxxxxxxP", 4, ctypes.addressof(buf)))
    if libc.prctl(38, 1, 0, 0, 0) or libc.prctl(22, 2, prog, 0, 0):
        die("can't set a seccomp filter")
    os.execvp(cmd[0], cmd)


def run_config(config, src, tests, keep):
    abi, libc = config.split("-")
    results = {}
    root = f"{WORK}/{config}"
    for d in ("t", "proc", "dev", "tmp", "etc", STORE[1:]):
        os.makedirs(f"{root}/{d}")
    lib = f"{root}/t/lib_inject.so"
    build_library(abi, src, lib)
    # What a program can reach
    elf = Elf(lib)
    exported = elf.defined()
    header = set(re.findall(r"\b(libinject_\w+)\(", re.sub(r"//.*|/\*.*?\*/", "", open(f"{src}/nvram.h").read(), flags=re.S)))
    missing = sorted((header | {n for n, _ in aliases()}) - exported)
    results["load/exports_every_function"] = ("fail", "not exported: " + " ".join(missing)) if missing else ("pass", "")
    leaked = sorted(n for n in exported - {n for n, _ in aliases()} if not n.startswith("libinject_"))
    results["load/exports_nothing_else"] = ("fail", "exported: " + " ".join(leaked)) if leaked else ("pass", "")
    wanted = [n for n in results if fnmatch.fnmatch(n, tests)]
    results = {n: results[n] for n in wanted}

    if not ABIS[abi].qemu:
        shutil.rmtree(root)
        return results

    build_programs(config, root, f"{WORK}/gen")
    native = NATIVE if abi == os.uname().machine else ""
    qemu = f"{QEMU_DIR}/qemu-{ABIS[abi].qemu}"
    qemu = os.path.realpath(qemu + "-static" if os.path.exists(qemu + "-static") else qemu)
    bind = "/nix" if qemu.startswith("/nix/") and not native else ""
    if native:
        qemu = sys.executable
        for f in glob.glob(root + "/lib/*") + glob.glob(root + "/t/*"):
            os.chmod(f, 0o755)
    if bind:
        os.makedirs(root + bind)

    def guest(*args, env={}, secs=60):
        env = {"LD_PRELOAD": "/t/lib_inject.so", "LD_LIBRARY_PATH": "/t:/lib", "TEST_ENV": "from_env", **env}
        cmd = [sys.executable, os.path.abspath(__file__), NO_SYNC, "unshare", "-rmpf", "--kill-child", "sh", "-c", RUNNER.replace("$STORE", STORE), "sh", root, qemu, bind,
               *(x for k, v in env.items() for x in ("-E", f"{k}={v}")), *args]
        if ABIS[abi].qemu.startswith("mips64") or ABIS[abi].qemu.startswith("mipsn32"):
            cmd[cmd.index("-E"):cmd.index("-E")] = ["-cpu", "MIPS64R2-generic"]
        try:
            p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                               timeout=secs, env={"PATH": os.environ["PATH"], "native": native})
        except subprocess.TimeoutExpired as e:
            return "hang", (e.stdout or b"").decode(errors="replace")
        return p.returncode, p.stdout.decode(errors="replace")

    def cases(prefix, env):
        rc, out = guest("/t/cases", tests[len(prefix):] if prefix and tests.startswith(prefix) else tests, env=env, secs=300)
        found = re.findall(r"^RESULT (\S+) (\w+) ?(.*)$", out, re.M)
        results.update({prefix + n: (r, msg) for n, r, msg in found})
        if "\nEND\n" not in "\n" + out:
            results[prefix + "all"] = ("hang" if rc == "hang" else "crash", f"exit {rc}: {out[-300:].strip()}")

    if not tests.startswith(("cut/", "now/")):
        cases("", {})
    if results.get("all", ("",))[0] == "hang":
        return results  # so would everything else
    # A program linked, or an environment set, to resolve everything at the start
    if tests == "*" or tests.startswith("now/"):
        rc, out = guest("/t/tiny", env={"LD_BIND_NOW": "1"})
        results["now/basic"] = ("pass", "") if "TINY OK" in out else ("fail", f"exit {rc}: {out[-300:].strip()}")
    for name, symbols in CUTS.items():
        if not fnmatch.fnmatch(name, tests):
            continue
        files = [f for f in glob.glob(root + "/lib/*") if re.search(r"/(libc|libuClibc|ld-musl)[-.]", f)]
        saved, gone = {}, set()
        for f in files:
            e = Elf(f)
            gone |= e.defined() & set(symbols)
            saved[f] = open(f, "rb").read()
            e.remove(symbols)
            open(f, "wb").write(e.data)
        # The program itself has to work without them, or the test says nothing.
        rc, out = guest("/t/tiny", "alone", env={"LD_PRELOAD": ""})
        if "TINY ALONE" not in out:
            results[name] = ("skip", f"this libc doesn't work without them: {out[-300:].strip()}")
        elif not gone:
            results[name] = ("broken", "the libc has none of them")
        else:
            rc, out = guest("/t/tiny")
            results[name] = ("pass", "") if "TINY OK" in out else ("fail", f"exit {rc}: {out[-300:].strip()}")
        for f, data in saved.items():
            open(f, "wb").write(data)
    if not keep:
        shutil.rmtree(root)
    return {n: (r, " ".join(m.split())) for n, (r, m) in results.items()}


def expectations(path):
    """[(test glob, [configuration globs], reason)]"""
    out, groups = [], {}
    for i, line in enumerate(open(path), 1):
        if line.startswith("@"):
            name, configs = line.split("=", 1)
            groups[name.strip()] = configs.split()
        elif line.strip() and not line.startswith("#"):
            try:
                test, configs, reason = (x.strip() for x in line.split("|", 2))
            except ValueError:
                die(f"{path}:{i}: expected 'test | configurations | reason'")
            out.append((test, groups.get(configs) or configs.split(), reason))
    return out


def expects(configs, config):
    return any(fnmatch.fnmatch(config, c) for c in configs if c[0] != "!") and \
        not any(fnmatch.fnmatch(config, c[1:]) for c in configs if c[0] == "!")


def main():
    global CLANG, QEMU_DIR, WORK, RESOURCE
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-c", "--config", action="append", help="configurations to run (a glob, repeatable)")
    ap.add_argument("-t", "--tests", default="*", help="tests to run (a glob)")
    ap.add_argument("-j", "--jobs", type=int, default=min(os.cpu_count(), 12))
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--src", default=os.path.dirname(HERE), help="the library's source")
    ap.add_argument("--expect", default=f"{HERE}/expected-failures.txt")
    ap.add_argument("--results", help="write every result to this file")
    ap.add_argument("--fetch", action="store_true", help="only download and build the toolchains")
    ap.add_argument("--keep", action="store_true", help="keep the work directory")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()

    configs = [c for c in sources() if "-" in c and c != "compiler-rt"]
    if args.config:
        configs = [c for c in configs if any(fnmatch.fnmatch(c, g) for g in args.config)]
    if args.list:
        return print("\n".join(configs))
    if not configs:
        die("no such configuration")
    CLANG = tool("CLANG", "clang-20")
    lld = tool("LLD", "ld.lld-20", "ld.lld")
    QEMU_DIR = os.environ.get("QEMU_DIR") or os.path.dirname(shutil.which("qemu-mips-static") or shutil.which("qemu-mips") or die("no qemu-user found; set QEMU_DIR"))
    RESOURCE = run([CLANG, "-print-resource-dir"]).strip() + "/include"
    expected = expectations(args.expect)
    src = os.path.abspath(args.src)

    start = time.time()
    WORK = tempfile.mkdtemp(prefix="libnvram-tests-")
    try:
        os.makedirs(WORK + "/bin")
        os.symlink(lld, WORK + "/bin/ld.lld")
        os.environ["PATH"] = f"{WORK}/bin:{os.environ['PATH']}"
        os.makedirs(WORK + "/gen")
        generate(WORK + "/gen")
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for name in ("musl", "compiler-rt"):
                get_source(name)
            list(pool.map(musl_headers, sorted({a.headers for a in ABIS.values()})))
            fetched = [c for c in configs if sources()[c][0][0] != "same-as"]
            list(pool.map(sysroot, fetched))
            list(pool.map(sysroot, configs))
            if args.fetch:
                return
            log(f"toolchains ready after {time.time() - start:.0f} s")
            jobs = {pool.submit(run_config, c, src, args.tests, args.keep): c for c in configs}
            results = {}
            for f in concurrent.futures.as_completed(jobs):
                try:
                    results[jobs[f]] = f.result()
                except Exception as e:
                    log(f"{jobs[f]}: {e}")
                    results[jobs[f]] = {"all": ("broken", "it didn't build or run")}
                log(f"{jobs[f]}: {collections.Counter(r for r, _ in results[jobs[f]].values()).most_common()}")
    finally:
        if args.keep:
            log(f"work directory: {WORK}")
        else:
            subprocess.run(["chmod", "-R", "u+rwX", WORK])
            shutil.rmtree(WORK, ignore_errors=True)

    bad, known, passed, skipped, used, lines = [], 0, 0, 0, set(), []
    for c in configs:
        for t, (r, msg) in sorted(results[c].items()):
            reasons = [i for i, (test, cs, _) in enumerate(expected) if fnmatch.fnmatch(t, test) and expects(cs, c)]
            used.update(reasons)
            if r == "pass":
                passed += 1
                verdict = "FIXED" if any(not expected[i][2].startswith("varies:") for i in reasons) else "ok"
            elif r == "skip":
                skipped += 1
                verdict = "skipped"
            elif r == "broken":
                verdict = "BROKEN"
            else:
                verdict = "known" if reasons else "FAIL"
                known += bool(reasons)
            lines.append(f"{verdict}\t{c}\t{t}\t{r}\t{msg}")
            if verdict in ("FIXED", "FAIL", "BROKEN"):
                bad.append(lines[-1])
    if args.verbose:
        print("\n".join(lines))
    if args.results:
        open(args.results, "w").write("\n".join(lines) + "\n")
    print("\n".join(bad[:400]))
    unused = []
    if args.tests == "*" and not args.config:
        unused = [f"{e[0]} | {' '.join(e[1])}" for i, e in enumerate(expected) if i not in used]
        for u in unused:
            print(f"UNUSED\t{u}: no test matches this expected failure")
    print(f"{len(configs)} configurations, {sum(map(len, results.values()))} tests: {passed} passed, {known} known failures, "
          f"{skipped} skipped, {len(bad)} unexpected results, in {time.time() - start:.0f} s")
    if bad:
        print("FAIL: a new failure.  FIXED: an expected failure that passes: remove it from the list.  BROKEN: the test can't run.")
    sys.exit(bool(bad or unused))


if __name__ == "__main__":
    if sys.argv[1:2] == [NO_SYNC]:
        without_sync(sys.argv[2:])
    main()
