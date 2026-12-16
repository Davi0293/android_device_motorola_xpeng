#!/usr/bin/env python3
"""Stage the local XpengParts NPU bundle for a PixelOS source build."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
from urllib.request import urlopen


DEFAULT_ARCHIVE_URL = (
    "https://github.com/Davi0293/android_device_motorola_xpeng/releases/download/"
    "npu-bundle-v2/xpeng-parts-npu-bundle.tar.zst"
)

RUNTIME_LIBRARIES = {
    "libcdsprpc": [],
    "libQnnSystem": [],
    "libQnnHtpV68Stub": ["xpeng_nn_libcdsprpc"],
    "libQnnHtp": [],
    "libonnxruntime": [],
}
MODELS = {
    "depth": "da2_mm_ctx",
    "denoise": "nafnet_ctx",
}
LICENSE_FILES = {
    "qnndoc/NOTICE.txt": "licenses/qnn-runtime-2.42.0/NOTICE.txt",
    "qnndoc/LICENSE.pdf": "licenses/qnn-runtime-2.42.0/LICENSE.pdf",
    "denoisedoc/LICENSE-NAFNet.txt": "licenses/nafnet/LICENSE.txt",
}


def install_etc(name, path, subdir):
    return f"""prebuilt_etc {{
    name: "{name}",
    system_ext_specific: true,
    src: "{path}",
    sub_dir: "xpeng/nn/{subdir}",
    filename_from_src: true,
}}
"""


def verify(bundle, parts):
    inputs = {"ort/libonnxruntime.so": "lib/arm64/libonnxruntime.so"}
    inputs.update({f"qnn/{lib}.so": f"lib/arm64/{lib}.so" for lib in [
        "libQnnHtp", "libQnnHtpV68Stub", "libQnnHtpV68Skel", "libQnnSystem",
    ]})
    for directory, basename in MODELS.items():
        original_dir = "model" if directory == "depth" else directory
        for suffix in [".onnx", "_qnn.bin"]:
            inputs[f"{original_dir}/{basename}{suffix}"] = f"{directory}/{basename}{suffix}"
    inputs.update(LICENSE_FILES)
    for line in (parts / "runtime.sha256").read_text().splitlines():
        digest, filename = line.split()
        source = bundle / inputs[filename]
        with source.open("rb") as file:
            if hashlib.file_digest(file, "sha256").hexdigest() != digest:
                raise ValueError(f"SHA-256 mismatch for {source}")


def stage(bundle, headers, parts):
    destination = parts / "nn-bundle"
    if destination.exists():
        raise ValueError(f"{destination} already exists. Move it aside before provisioning a new bundle.")
    verify(bundle, parts)

    with tempfile.TemporaryDirectory(dir=parts) as temporary:
        root = Path(temporary) / "nn-bundle"
        root.mkdir()
        shutil.copytree(headers, root / "headers")
        (root / "lib").mkdir()
        modules = []
        packages = []

        for lib, deps in RUNTIME_LIBRARIES.items():
            name = f"xpeng_nn_{lib}"
            filename = f"{lib}.so"
            shutil.copyfile(bundle / "lib/arm64" / filename, root / "lib" / filename)
            modules.append(f"""cc_prebuilt_library_shared {{
    name: "{name}",
    stem: "{lib}",
    system_ext_specific: true,
    compile_multilib: "64",
    relative_install_path: "xpeng-nn",
    srcs: ["lib/{filename}"],
    shared_libs: {json.dumps(["liblog", *deps])},
    stl: "none",
    strip: {{ none: true }},
}}
""")

        modules.append("""cc_library_shared {
    name: "libxpnn",
    system_ext_specific: true,
    compile_multilib: "64",
    relative_install_path: "xpeng-nn",
    srcs: [":xpeng_parts_nn_src"],
    local_include_dirs: ["headers"],
    header_libs: ["jni_headers"],
    shared_libs: ["liblog", "xpeng_nn_libonnxruntime"],
    cpp_std: "c++20",
    stl: "c++_static",
    rtti: true,
    cppflags: ["-fexceptions"],
}
""")

        (root / "dsp").mkdir()
        skel = "libQnnHtpV68Skel.so"
        shutil.copyfile(bundle / "lib/arm64" / skel, root / "dsp" / skel)
        modules.append(install_etc("xpeng_nn_dsp", f"dsp/{skel}", "dsp"))
        packages.append("xpeng_nn_dsp")

        for directory, model in MODELS.items():
            (root / directory).mkdir()
            for filename in [f"{directory}.properties", f"{model}.onnx", f"{model}_qnn.bin"]:
                relative = f"{directory}/{filename}"
                source = parts / filename if filename.endswith(".properties") else bundle / relative
                shutil.copyfile(source, root / relative)
                name = f"xpeng_nn_{directory}_{filename}"
                modules.append(install_etc(name, relative, directory))
                packages.append(name)

        for path in sorted((bundle / "licenses").rglob("*")):
            if path.is_file():
                relative = path.relative_to(bundle)
                output = root / relative
                output.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, output)
                name = "xpeng_nn_" + "_".join(relative.parts)
                modules.append(install_etc(name, relative.as_posix(), relative.parent.as_posix()))
                packages.append(name)

        (root / "Android.bp").write_text("\n".join(modules))
        (root / "product.mk").write_text(
            "\n".join(f"PRODUCT_PACKAGES += {name}" for name in packages)
            + "\n"
        )
        root.rename(destination)


def stage_archive(source, parts):
    destination = parts / "nn-bundle"
    if destination.exists():
        raise ValueError(f"{destination} already exists. Move it aside before provisioning a new bundle.")

    expected = (parts / "nn-bundle.sha256").read_text().split()[0]
    with tempfile.TemporaryDirectory(dir=parts) as temporary:
        output = Path(temporary)
        if source.startswith("https://"):
            archive = output / "bundle.tar.zst"
            print(f"[xpeng-npu] Downloading {source} ...")
            with urlopen(source, timeout=300) as response, archive.open("wb") as file:
                shutil.copyfileobj(response, file, length=1024 * 1024)
        else:
            if "://" in source:
                raise ValueError("The NPU archive URL must use HTTPS")
            archive = Path(source)

        with archive.open("rb") as file:
            if hashlib.file_digest(file, "sha256").hexdigest() != expected:
                raise ValueError(f"SHA-256 mismatch for {source}")
        subprocess.run(["tar", "--zstd", "-xf", str(archive), "-C", output], check=True)
        (output / "nn-bundle" / ".archive.sha256").write_text(expected + "\n")
        (output / "nn-bundle").rename(destination)
        print(f"[xpeng-npu] Staged NPU bundle into {destination}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path, nargs="?", help="output of xpeng-parts/nn/build-nn.sh")
    parser.add_argument("headers", type=Path, nargs="?", help="headers/ from the ONNX Runtime Android QNN AAR")
    parser.add_argument("--archive", metavar="FILE_OR_HTTPS_URL", help="stage the pinned NPU bundle archive")
    parser.add_argument("--download", action="store_true", help="download and stage the pinned GitHub Release archive")
    args = parser.parse_args()
    parts = Path(__file__).resolve().parent
    try:
        if args.download:
            if args.archive or args.bundle or args.headers:
                parser.error("--download takes the place of --archive, bundle, and headers")
            stage_archive(DEFAULT_ARCHIVE_URL, parts)
        elif args.archive:
            if args.bundle or args.headers:
                parser.error("--archive takes the place of bundle and headers")
            stage_archive(args.archive, parts)
        else:
            if not args.bundle or not args.headers:
                parser.error("provide bundle and headers, or use --download / --archive")
            if not (args.headers / "onnxruntime_cxx_api.h").is_file():
                parser.error("headers must contain onnxruntime_cxx_api.h")
            stage(args.bundle, args.headers, parts)
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
