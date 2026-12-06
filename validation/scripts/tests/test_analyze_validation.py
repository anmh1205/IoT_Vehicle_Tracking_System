import importlib.util
from pathlib import Path


SCRIPT = Path(__file__).resolve().parents[1] / "analyze-validation.py"
SPEC = importlib.util.spec_from_file_location("analyze_validation", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def test_counts_firmware_boot_status_banners(tmp_path):
    log = tmp_path / "serial.log"
    log.write_text("I (44) BOARD: boot reset=POWERON wake=NONE\nnoise\nW (88) BOARD: boot reset=SW wake=GPIO\n", encoding="utf-8")
    assert MODULE.count_resets([log]) == [{"file": str(log), "boot_count": 2, "reset_reasons": {"POWERON": 1, "SW": 1}}]


def test_t5_reports_first_explicit_cutoff_and_recovery(tmp_path):
    data = "step_voltage_v,timestamp,dmm_reading_v,board_current_ma,device_state\n12.0,2026-12-04T10:00:00Z,11.98,32,DRIVING\n11.9,2026-12-04T10:01:00Z,11.88,1.2,CUTOFF\n12.3,2026-12-04T10:02:00Z,12.29,8,RECOVERED\n"
    path = tmp_path / "steps.csv"
    path.write_text(data, encoding="utf-8")
    result = MODULE.analyze_t5(path)
    assert result["cutoff"]["dmm_reading_v"] == "11.88"
    assert result["recovery"]["timestamp"] == "2026-12-04T10:02:00Z"


def test_t5_does_not_infer_unlabeled_transition(tmp_path):
    path = tmp_path / "steps.csv"
    path.write_text("step_voltage_v,timestamp,dmm_reading_v,board_current_ma,device_state\n11.8,t,11.8,0.5,unknown\n", encoding="utf-8")
    assert MODULE.analyze_t5(path)["cutoff"] is None
    assert MODULE.analyze_t5(path)["recovery"] is None
