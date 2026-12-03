"""Exercise the portal's unauthenticated packet and HTTP input validators."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def test_portal_helpers():
    component = Path(__file__).resolve().parents[1]
    compiler = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
    assert compiler, "A C compiler is required for portal helper regressions"
    with tempfile.TemporaryDirectory(prefix="ivts-portal-") as directory:
        executable = Path(directory) / ("portal-helpers.exe" if os.name == "nt" else "portal-helpers")
        flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-pedantic"]
        if os.environ.get("IVTS_HOST_SANITIZE") == "1":
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-no-pie"]
        subprocess.run([
            compiler, *flags, "-I", str(component / "src"),
            str(component / "tests/portal_helpers_fixture.c"),
            str(component / "src/portal_security.c"), str(component / "src/portal_dns.c"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=5)
