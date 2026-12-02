"""Keep SDK-free transport checks in the firmware's normal pytest entry point."""
import importlib.util

from host_build import FIRMWARE


def test_portal_transport_input_boundaries():
    source = FIRMWARE / "components/config-portal/tests/test_portal_helpers.py"
    spec = importlib.util.spec_from_file_location("ivts_portal_helpers", source)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.test_portal_helpers()
