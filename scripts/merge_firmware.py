# PlatformIO post-build script: merge bootloader + partitions + app + LittleFS into one .bin
# Usage:
#   pio run -t buildfs -e s3touch   # build the LittleFS image first
#   pio run -t merge -e s3touch

Import("env")

import os
from os.path import join
import subprocess


# Offset of the default LittleFS web-assets partition from partitions/plane_radar.csv.
FS_OFFSET = "0xA10000"


def merge_firmware(source, target, env):
    build_dir = env.subst("$BUILD_DIR")
    progname = env.subst("${PROGNAME}")
    framework_dir = env.PioPlatform().get_package_dir("framework-arduinoespressif32")
    esptool = join(env.PioPlatform().get_package_dir("tool-esptoolpy"), "esptool.py")
    boot_app0 = join(framework_dir, "tools", "partitions", "boot_app0.bin")
    merged = join(build_dir, "firmware-merged.bin")
    mcu = env.BoardConfig().get("build.mcu", "esp32s3")
    flash_size = env.BoardConfig().get("upload.flash_size", "16MB")

    bootloader = join(build_dir, "bootloader.bin")
    partitions = join(build_dir, "partitions.bin")
    firmware = join(build_dir, f"{progname}.bin")
    littlefs = join(build_dir, "littlefs.bin")

    for path, label in (
        (bootloader, "bootloader.bin"),
        (partitions, "partitions.bin"),
        (boot_app0, "boot_app0.bin"),
        (firmware, f"{progname}.bin"),
    ):
        if not os.path.isfile(path):
            raise FileNotFoundError(f"Missing {label}: {path}")

    if not os.path.isfile(littlefs):
        print("littlefs.bin missing - running buildfs first...")
        project_dir = env.subst("$PROJECT_DIR")
        env_name = env.subst("$PIOENV")
        buildfs_cmd = [
            env.subst("$PYTHONEXE"),
            "-m",
            "platformio",
            "run",
            "-d",
            project_dir,
            "-e",
            env_name,
            "-t",
            "buildfs",
        ]
        result = subprocess.run(buildfs_cmd, check=False)
        if result.returncode != 0 or not os.path.isfile(littlefs):
            raise FileNotFoundError(
                f"Unable to produce littlefs.bin: {littlefs}\n"
                "Tried: pio run -t buildfs"
            )

    cmd = [
        env.subst("$PYTHONEXE"),
        esptool,
        "--chip",
        mcu,
        "merge_bin",
        "-o",
        merged,
        "--flash_mode",
        "keep",
        "--flash_freq",
        "80m",
        "--flash_size",
        flash_size,
        "0x0",
        bootloader,
        "0x8000",
        partitions,
        "0xe000",
        boot_app0,
        "0x10000",
        firmware,
        FS_OFFSET,
        littlefs,
    ]
    print(f"Merging flash image -> {merged}")
    env.Execute(" ".join(f'"{c}"' if " " in c else c for c in cmd))
    return None


env.AddCustomTarget(
    name="merge",
    dependencies=["${BUILD_DIR}/${PROGNAME}.bin"],
    actions=env.Action(merge_firmware, "Merging flash image for web flasher"),
    title="Merge firmware",
    description="Create firmware-merged.bin (bootloader + partitions + app + LittleFS)",
)
