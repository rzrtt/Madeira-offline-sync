#!/usr/bin/env python3
"""opengl32's wow64 thunks convert 32-bit guest pointers on iOS (patches/wine-opengl-winios.patch).

A 32-bit OpenGL program (Hacknet: FNA on SDL2, Wine Mono under WoW64) crashed in the first wgl
call: virtual_ios.c binds opengl32's wow64 table for 32-bit callers, but the build compiled the
unpatched thunks, whose get_teb64() reads TEB32->WowTebOffset through the raw guest address
(ldrsw x9, [x8, #0xfdc] with x8 = 0x302000, the TEB32 really at 0x7100302000). The patch existed;
no build script applied it.

Part A (always): every build that compiles the wine tree applies patches/wine-*.patch first,
build/ntdll-unix/build.sh refuses opengl32 objects without the guest window base, and the CI
cache keys and the Windows runtime component change with the patches.
Part B (needs the wine checkout): the patch applies on the wine pin (or is applied), the pin's
own get_teb64() is the raw conversion that crashed, in the patched wow64 thunks every remaining
ULongToPtr() converts a handle, a callback, a size or a buffer offset, never memory, and both
unix call tables list the pin's enum unix_funcs (unixlib.h) in its order.
Part C (needs a C compiler; CC overrides): the production ios_wow_host_ptr() (wine/unixlib.h)
and the patched get_teb64(), copy_wow64_ptr32s() and wow64_buffer_ptr() run against a simulated
guest window: the TEB32 at guest 0x302000 is read inside the window, embedded pointers gain the
window base, buffer offsets do not, and without a window everything is the old ULongToPtr().
"""
from pathlib import Path
import json, os, re, shlex, shutil, subprocess, sys, tempfile

root = Path(__file__).resolve().parents[2]
patch = root / "patches/wine-opengl-winios.patch"
wine = root / "wine"


def read(path):
    return (root / path).read_text(encoding="utf-8")


def fail(message):
    print("FAIL: " + message)
    sys.exit(1)


# ---- Part A: the build applies the patch, and says so when it is missing
apply = read("patches/apply.sh")
for needle in ['patches=("$R"/patches/wine-*.patch)', 'S="$R/wine"', "git -C \"$S\" apply --reverse --check",
               "git -C \"$S\" apply --check", "exit 1"]:
    assert needle in apply, ("patches/apply.sh", needle)
assert patch.is_file(), patch

callers = {
    "tools/build/build-wine.sh": ('bash "$ROOT/patches/apply.sh"', "../configure"),
    "build/wine-i386/build.sh": ('bash "$R/patches/apply.sh"', "../configure"),
    "build/ntdll-unix/build.sh": ('bash "$REPO_ROOT/patches/apply.sh"', 'dlls/opengl32/unix_wgl.c" "opengl32_wgl"'),
}
for path, (call, first_use) in callers.items():
    text = read(path)
    assert call in text, (path, "does not apply the Wine patches")
    assert text.index(call) < text.index(first_use), (path, "applies the Wine patches after it uses the tree")

ntdll = read("build/ntdll-unix/build.sh")
thunks_compile = ntdll.index('dlls/opengl32/unix_thunks.c" "opengl32_thunks"')
guard = ntdll.find("_ios_wow_base$", thunks_compile)
assert guard > thunks_compile, "ntdll-unix must check the compiled opengl32 objects for the guest window base"
assert ntdll.index("for obj in opengl32_wgl opengl32_thunks") > thunks_compile
assert ntdll.index('"$OBJ_DIR/opengl32_thunks.o"', guard) > guard, "the check runs before the archive is built"

workflow = read(".github/workflows/build.yml")
for marker in ["key=i386-windows-", "-wine-host-", "-dxmt-ios-"]:
    line = next(l for l in workflow.splitlines() if marker in l)
    for glob in ["'patches/apply.sh'", "'patches/wine-*.patch'"]:
        assert glob in line, (marker, glob)
windows = json.loads(read("tools/build/runtime-components.json"))["windows"]["inputs"]
assert "patches/apply.sh" in windows and "patches/wine-*.patch" in windows, windows
assert "python3 tests/host/check-opengl-wow64-thunks.py" in workflow, "the plan job runs this check"
print("PASS: build-wine, wine-i386 and ntdll-unix apply patches/wine-*.patch before they use the tree; "
      "ntdll-unix refuses opengl32 objects without ios_wow_base; CI keys and the runtime component follow the patches")

# ---- Part B: the patch against the pinned wine tree
if not (wine / ".git").exists() or not shutil.which("git"):
    print("SKIP: parts B and C need the wine checkout (git submodule update --init wine)")
    sys.exit(0)

def git(*args, cwd=wine, check=True):
    return subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True, check=check)

files = ["dlls/opengl32/unix_private.h", "dlls/opengl32/unix_thunks.c", "dlls/opengl32/unix_wgl.c"]
tmp = tempfile.TemporaryDirectory()
if git("apply", "--reverse", "--check", str(patch), check=False).returncode == 0:
    patched = {f: (wine / f).read_text(encoding="utf-8") for f in files}
    state = "applied"
elif git("apply", "--check", str(patch), check=False).returncode == 0:
    work = Path(tmp.name) / "tree"
    for f in files + ["dlls/opengl32/make_opengl", "dlls/opengl32/Makefile.in", "LICENSE-MADEIRA.md"]:
        (work / f).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(wine / f, work / f)
    out = subprocess.run(["git", "apply", str(patch)], cwd=work, capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
    patched = {f: (work / f).read_text(encoding="utf-8") for f in files}
    state = "applies"
else:
    fail("patches/wine-opengl-winios.patch neither applies on nor is applied to wine %s"
         % git("rev-parse", "--short", "HEAD").stdout.strip())

pinned = git("show", "HEAD:dlls/opengl32/unix_private.h").stdout
assert re.search(r"TEB32 \*teb32_ptr = ULongToPtr\( teb32 \);\s*return \(TEB \*\)\(\(char \*\)teb32_ptr \+ "
                 r"teb32_ptr->WowTebOffset\);", pinned), "the pin's get_teb64 changed; recheck this test"
assert "ios_wow_host_ptr" not in pinned
private = patched["dlls/opengl32/unix_private.h"]
assert "TEB32 *teb32_ptr = ios_wow_host_ptr( teb32 );" in private
assert "#define get_teb64( teb32 ) get_teb64_from( (teb32), __func__ )" in private

# Every wow64 thunk names a guest TEB and goes through get_teb64; its remaining raw conversions
# are values that are not addresses in guest memory.
not_memory = {
    "hdc", "hDC", "hDc", "dc", "hReadDC", "hDrawDC",      # GDI handles
    "external_sync", "image", "clientBuffer",              # driver handles
    "callback", "userParam",                               # guest code and its cookie, called back in guest
    "offset", "size", "length", "readOffset", "writeOffset", "fontSize",  # GLintptr/GLsizeiptr values
    "indirect", "drawcount",                               # offsets into the bound indirect/parameter buffer
}
thunks = patched["dlls/opengl32/unix_thunks.c"]
bodies = re.findall(r"^static NTSTATUS (wow64_\w+)\( void \*args \)\n\{\n(.*?)^\}\n", thunks, re.M | re.S)
assert len(bodies) > 2500, len(bodies)
converted = 0
for name, body in bodies:
    # the guest TEB is only ever read through get_teb64 (some wgl thunks dispatch on the hdc instead)
    assert body.count("params->teb") == body.count("get_teb64( params->teb )"), name
    for field in re.findall(r"U[Ll]ongToPtr\(\s*params->(\w+)", body):
        assert field in not_memory, (name, field, "a guest pointer passed without ios_wow_host_ptr")
    converted += body.count("ios_wow_host_ptr(") + body.count("wow64_buffer_ptr(")
assert converted > 1000, converted
wgl = patched["dlls/opengl32/unix_wgl.c"]
for line in [l for l in wgl.splitlines() if re.search(r"U[Ll]ongToPtr\(", l)]:
    assert re.search(r"\.hdc = ULongToPtr\(params32->hdc\)|return ULongToPtr\( value \);", line), line

# The patch replaces unix_thunks.c only; the PE side calls by the numbers in the pin's unixlib.h.
# Both tables must list the pin's enum unix_funcs in its order, or every call lands elsewhere.
enum = re.search(r"enum unix_funcs\s*\{(.*?)\};", (wine / "dlls/opengl32/unixlib.h").read_text(encoding="utf-8"), re.S)[1]
ids = [re.sub(r"^unix_", "", n) for n in re.findall(r"^\s*(unix_\w+)\s*,", enum, re.M)]
for table in ["__wine_unix_call_funcs", "__wine_unix_call_wow64_funcs"]:
    body = re.search(r"const unixlib_entry_t %s\[\] =\s*\{(.*?)\};" % table, thunks, re.S)[1]
    entries = [re.sub(r"^(wow64_)?(wgl_|gl_|ext_)?", "", e) for e in re.findall(r"^\s*(\w+),", body, re.M)]
    assert entries == ids, (table, len(entries), len(ids),
                            next(((i, a, b) for i, (a, b) in enumerate(zip(entries, ids)) if a != b), None))
print(f"PASS: the patch {state} on wine {git('rev-parse', '--short', 'HEAD').stdout.strip()}; the pin's get_teb64 "
      f"is the raw conversion that crashed; {len(bodies)} patched wow64 thunks, {converted} guest pointers "
      f"converted, no raw conversion of guest memory left; both tables follow the pin's {len(ids)} unix_funcs")

# ---- Part C: the conversions, compiled
cc = shlex.split(os.environ["CC"]) if os.environ.get("CC") else None
for name in ["cc", "clang", "gcc"]:
    if not cc and shutil.which(name):
        cc = [name]
if not cc:
    print("SKIP: part C needs a C compiler (cc, clang or gcc on PATH, or CC)")
    sys.exit(0)

unixlib = (wine / "include/wine/unixlib.h").read_text(encoding="utf-8")
a = unixlib.index("#ifndef __MADEIRA_IOS_WOW_HOST_PTR")
b = unixlib.index("#endif /* __MADEIRA_IOS_WOW_HOST_PTR */") + len("#endif /* __MADEIRA_IOS_WOW_HOST_PTR */")
host_ptr = unixlib[a:b]
a = private.index("static inline void *copy_wow64_ptr32s(")
b = private.index("static inline TEB *get_teb64_from(")
b = private.index("\n}\n", b) + 3
helpers = private[a:b]

harness = r"""
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t ULONG; typedef int32_t LONG; typedef uintptr_t ULONG_PTR, UINT_PTR;
typedef unsigned int GLenum; typedef int GLint;
#define ULongToPtr(u) ((void *)(ULONG_PTR)(ULONG)(u))
#define PtrToUlong(p) ((ULONG)(ULONG_PTR)(p))
#define GL_ARRAY_BUFFER_BINDING        0x8894
#define GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EF
#define GL_QUERY_BUFFER_BINDING        0x9193
struct opengl_funcs { void (*p_glGetIntegerv)( GLenum, GLint * ); };
typedef struct { const struct opengl_funcs *glTable; } TEB;
typedef struct { char pad[0xfdc]; LONG WowTebOffset; char tail[0x1000 - 0xfe0]; } TEB32;
_Static_assert( offsetof(TEB32, WowTebOffset) == 0xfdc, "the crash read [teb32 + 0xfdc]" );

static ULONG_PTR base;   /* the guest window base; 0 = no window (64-bit caller, other platforms) */
ULONG_PTR ios_wow_base(void);
""" + host_ptr + r"""
ULONG_PTR ios_wow_base(void) { return base; }
unsigned int madeira_gl_wow64_calls;
static const char *last_thunk;
void madeira_gl_count_call( const char *thunk ) { last_thunk = thunk; }
static ULONG query_value;
void *wow64_query_buffer_ptr( TEB *teb, ULONG value ) { (void)teb; query_value = value; return (void *)0x51; }
static GLint bound;
static void get_integerv( GLenum binding, GLint *value ) { (void)binding; *value = bound; }
""" + helpers + r"""
static TEB *wow64_glFinish_probe( ULONG teb32 ) { return get_teb64( teb32 ); }

#define CHECK(c, n) do { if (!(c)) { printf( "check %d failed: %s\n", n, #c ); return n; } } while (0)
int main(void)
{
    enum { WINDOW = 0x304000 };
    char *window = calloc( 1, WINDOW );
    struct opengl_funcs funcs = { get_integerv };
    TEB *teb64; TEB32 *teb32; ULONG *ptrs; void **host;

    if (!window) return 99;
    base = (ULONG_PTR)window;
    /* guest 0x302000 is the TEB32 (x8 in the crash), its 64-bit TEB 0x2000 below it */
    teb32 = (TEB32 *)(window + 0x302000);
    teb32->WowTebOffset = -0x2000;
    teb64 = (TEB *)(window + 0x300000);
    teb64->glTable = &funcs;

    CHECK( wow64_glFinish_probe( 0x302000 ) == teb64, 1 );
    CHECK( madeira_gl_wow64_calls == 1 && last_thunk && !strcmp( last_thunk, "wow64_glFinish_probe" ), 2 );
    CHECK( ios_wow_host_ptr( 0 ) == NULL, 3 );
    CHECK( ios_wow_host_ptr( 0x1234 ) == window + 0x1234, 4 );
    CHECK( ios_wow_guest_ptr32( window + 0x1234 ) == 0x1234 && ios_wow_guest_ptr32( NULL ) == 0, 5 );

    /* an embedded array of guest pointers (glShaderSource strings, ...) */
    ptrs = (ULONG *)(window + 0x301000);
    ptrs[0] = 0x1000; ptrs[1] = 0; ptrs[2] = 0x2000;
    host = copy_wow64_ptr32s( 0x301000, 3 );
    CHECK( host && host[0] == window + 0x1000 && host[1] == NULL && host[2] == window + 0x2000, 6 );
    free( host );

    /* pointer-or-offset parameters (glVertexAttribPointer, glDrawElements, glTexImage2D) */
    bound = 0;
    CHECK( wow64_buffer_ptr( teb64, GL_ARRAY_BUFFER_BINDING, 0x40 ) == (void *)0x40, 7 );
    CHECK( wow64_buffer_ptr( teb64, GL_ARRAY_BUFFER_BINDING, 0x200000 ) == window + 0x200000, 8 );
    bound = 7;
    CHECK( wow64_buffer_ptr( teb64, GL_ARRAY_BUFFER_BINDING, 0x200000 ) == (void *)0x200000, 9 );
    CHECK( wow64_buffer_ptr( teb64, GL_QUERY_BUFFER_BINDING, 0x20 ) == (void *)0x51 && query_value == 0x20, 10 );
    host = copy_wow64_buffer_ptr32s( teb64, GL_PIXEL_UNPACK_BUFFER_BINDING, 0x301000, 3 );
    CHECK( host && host[0] == (void *)0x1000 && host[2] == (void *)0x2000, 11 );
    free( host );
    bound = 0;
    host = copy_wow64_buffer_ptr32s( teb64, GL_PIXEL_UNPACK_BUFFER_BINDING, 0x301000, 3 );
    CHECK( host && host[0] == window + 0x1000 && host[1] == NULL && host[2] == window + 0x2000, 12 );
    free( host );

    /* no window: exactly the ULongToPtr the thunks had */
    base = 0;
    CHECK( ios_wow_host_ptr( 0x1234 ) == (void *)0x1234, 13 );
    CHECK( wow64_buffer_ptr( teb64, GL_ARRAY_BUFFER_BINDING, 0x200000 ) == (void *)0x200000, 14 );
    puts( "ok" );
    return 0;
}
"""
with tempfile.TemporaryDirectory() as t:
    c = Path(t) / "wow64_gl.c"
    c.write_text(harness, encoding="utf-8")
    exe = Path(t) / ("wow64_gl.exe" if os.name == "nt" else "wow64_gl")
    out = subprocess.run(cc + ["-std=gnu11", "-O1", "-Wall", "-Wno-unused-function", "-DWINE_IOS=1",
                               str(c), "-o", str(exe)], capture_output=True, text=True)
    assert out.returncode == 0, out.stdout + out.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0 and run.stdout.strip() == "ok", (run.returncode, run.stdout, run.stderr)
tmp.cleanup()
print("PASS: the TEB32 at guest 0x302000 is read inside the window (not at 0x302fdc); embedded guest pointers "
      "gain the window base, buffer offsets and NULL do not; without a window it is ULongToPtr")
