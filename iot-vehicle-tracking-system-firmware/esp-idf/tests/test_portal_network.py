"""Check the captive network's DHCP contract and OS-probe HTTP responses."""
import subprocess

import pytest

from host_build import FIRMWARE, build_fixture


@pytest.fixture(scope="module")
def network_executable(tmp_path_factory):
    source = FIRMWARE / "components/config-portal/src"
    executable = tmp_path_factory.mktemp("portal-network") / "portal-network-fixture"
    includes = [FIRMWARE / "tests/portal_stubs", FIRMWARE / "tests/stubs", source]
    build_fixture(executable, [FIRMWARE / "tests/portal_network_fixture.c", source / "portal_network.c",
                              source / "portal_http.c"], [flag for path in includes for flag in ("-I", path)])
    return executable


@pytest.mark.parametrize("failure", [-1, 0, 1, 2, 3, 4, "stopped"])
def test_dhcp_advertises_captive_dns_and_stops_on_error(network_executable, failure):
    subprocess.run([network_executable, "dhcp", str(failure)], check=True, timeout=5)


@pytest.mark.parametrize("uri", ["/generate_204", "/gen_204", "/hotspot-detect.html",
                                 "/library/test/success.html", "/connecttest.txt", "/ncsi.txt",
                                 "/redirect", "/canonical.html", "/"])
@pytest.mark.parametrize("origin", ["trusted", "probe-host"])
def test_os_probe_redirect_and_canonical_landing(network_executable, origin, uri):
    subprocess.run([network_executable, origin, uri], check=True, timeout=5)
