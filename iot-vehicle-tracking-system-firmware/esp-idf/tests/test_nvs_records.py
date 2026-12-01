import subprocess

from host_build import CORE, FIRMWARE, PLATFORM, build_fixture


def test_nvs_intent_envelope_and_boot_checkpoint(tmp_path):
    components = FIRMWARE / "components"
    app = components / "app"
    storage = components / "storage"
    tests = FIRMWARE / "tests"
    includes = [tests / "stubs", PLATFORM / "include", app / "src", storage / "include", storage / "src"]
    executable = tmp_path / "nvs-records-fixture"
    build_fixture(
        executable,
        [tests / "nvs_records_fixture.c", app / "src/persist/app_records.c", storage / "src/nvs/nvs_store.c",
         CORE / "src/base/crc32.c", CORE / "src/base/str.c", CORE / "src/model/config.c", PLATFORM / "src/platform.c"],
        ["-ffunction-sections", "-Wl,--gc-sections", *(flag for path in includes for flag in ("-I", path))],
    )
    subprocess.run([executable], check=True, timeout=5)
