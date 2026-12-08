# Validation raw logs

Keep raw instrument exports and console captures here; do not create example or
synthetic logs in this directory. Each test uses its own directory:

```text
validation/logs/
  T1/serial.log
     scope.csv                 # or unmodified native oscilloscope export
     notes.md
  T3/serial.log
     events.csv
     notes.md
  T4/current.csv
     serial.log
     notes.md
  T5/steps.csv
     serial.log
     notes.md
```

Use the test ID exactly as shown. Keep original files unchanged; place
normalizations or derived reports alongside them with a clear derived filename.
Record firmware and board revision, test date, operator, equipment make/model,
calibration status, wiring, units, and relevant conditions in `notes.md`.
Serial captures should be plain text with the original ESP-IDF console lines
and timestamps preserved. CSV files should include a header row and use decimal
points and explicit units in column names. Never store fabricated or reconstructed
measurements as raw data.
