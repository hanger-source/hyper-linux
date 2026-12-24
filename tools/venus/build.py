"""Build the Apple Silicon Venus worker and stage the ARM64 Linux ICD."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess as sp


HERE = Path(__file__).resolve().parent
REVISION = "bfec2d27c3953ee0530c459c2f5d042c2b619fa1"
MESA = "f47b7a31bf99b07d1cc64ec60afa62f8a939f951"
PROTOCOL = "ca19b6358d7cc491bc3e4de76f04c6700876a8fa"


def check_source(repo, expected):
    revision = sp.check_output(["git", "-C", repo, "rev-parse", "HEAD"], text=True).strip()
    if revision != expected:
        raise ValueError(f"Expected {repo.name} at {expected}")
    sp.run(["git", "-C", repo, "diff", "--exit-code", "--quiet", "HEAD"], check=True)


def build_icd(mesa, protocol, sysroot, work, output):
    # The standalone protocol build installs generated C headers and its .pc file
    # into the caller's private cross-compilation sysroot.
    check_source(mesa, MESA)
    check_source(protocol, PROTOCOL)
    proto = work / "protocol"
    sp.run(["meson", "setup", proto, protocol, "--prefix=/usr", "--libdir=lib"], check=True)
    sp.run(["ninja", "-C", proto, "vn_protocol_driver.h", "vn_protocol_renderer.h"], check=True)
    sp.run(["meson", "install", "-C", proto, "--no-rebuild", "--destdir", sysroot], check=True)
    target = work / "mesa"
    # Ninja compiles Mesa with source paths relative to the build directory.
    # Keep the maintainer's home directory out of __FILE__ diagnostics.
    cross = work / "cross.ini"
    cross.write_text((HERE / "cross.ini.in").read_text()
                     .replace("@SYSROOT@", str(sysroot))
                     .replace("@MESA_REL@", os.path.relpath(mesa, target)))
    sp.run(["meson", "setup", target, mesa, "--cross-file", cross, "--prefix=/usr",
            "--libdir=lib/aarch64-linux-gnu", "--wrap-mode=nofallback", "-Dplatforms=x11",
            "-Dvulkan-drivers=virtio", "-Dgallium-drivers=", "-Dglx=disabled", "-Degl=disabled",
            "-Dgbm=disabled", "-Dllvm=disabled", "-Dbuildtype=release", "-Dvideo-codecs=",
            "-Dvulkan-manifest-per-architecture=false", "-Dopengl=false", "-Dgles1=disabled",
            "-Dgles2=disabled", "-Dxlib-lease=disabled", "-Dbuild-tests=false",
            "-Dshader-cache=disabled"], check=True)
    driver = Path("src/virtio/vulkan")
    library = "libvulkan_virtio.so"
    manifest = "virtio_icd.json"
    sp.run(["ninja", "-C", target, driver / library, driver / manifest], check=True)
    config = json.loads((target / driver / manifest).read_text())
    config["ICD"]["library_path"] = library
    (output / manifest).write_text(json.dumps(config, indent=2))
    shutil.copyfile(target / driver / library, output / library)
    shutil.copyfile(mesa / "docs/license.rst", output / "mesa-license.rst")


def build(repo, mesa, protocol, sysroot, work):
    work.mkdir(mode=0o700)
    source = work / "source"
    source.mkdir()
    with sp.Popen(["git", "-C", repo, "archive", REVISION], stdout=sp.PIPE) as archive:
        sp.run(["/usr/bin/tar", "-xf", "-", "-C", source], stdin=archive.stdout, check=True)
        if archive.wait():
            raise RuntimeError("Cannot extract the pinned Venus source")
    for name in ("transport", "sync", "memory", "angle-msaa"):
        sp.run(["/usr/bin/patch", "-f", "-F", "0", "-p1", "-i", HERE / (name + ".patch")],
               cwd=source, check=True)
    shutil.copyfile(HERE / "shared.c", source / "vtest/vtest_shm.c")
    build_dir = work / "build"
    env = dict(os.environ, LDFLAGS="-L/opt/homebrew/opt/molten-vk/lib")
    sp.run(["meson", "setup", build_dir, source, "-Dvenus=true", "-Drender-server=false",
            "-Ddefault_library=static", "-Dbuildtype=release"], env=env, check=True)
    sp.run(["ninja", "-C", build_dir, "vtest/virgl_test_server"], check=True)
    output = work / "bin"
    output.mkdir()
    (output / "guest").mkdir()
    build_icd(mesa, protocol, sysroot, work, output / "guest")
    shutil.copyfile(source / "COPYING", output / "COPYING")
    worker = output / "hl-venus"
    shutil.copy(build_dir / "vtest/virgl_test_server", worker)
    sp.run(["/usr/bin/codesign", "-f", "-s", "-", worker], check=True)
    print(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repo", type=Path, help="slp/virglrenderer checkout containing " + REVISION)
    parser.add_argument("mesa", type=Path, help="Mesa source at " + MESA)
    parser.add_argument("protocol", type=Path, help="venus-protocol source at " + PROTOCOL)
    parser.add_argument("sysroot", type=Path, help="private arm64 Linux development sysroot")
    parser.add_argument("work", type=Path, help="new private build directory")
    opts = parser.parse_args()
    build(opts.repo.resolve(), opts.mesa.resolve(), opts.protocol.resolve(),
          opts.sysroot.resolve(), opts.work.resolve())
