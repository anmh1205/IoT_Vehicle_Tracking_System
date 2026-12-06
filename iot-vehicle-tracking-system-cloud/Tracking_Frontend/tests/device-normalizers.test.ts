import test from 'node:test';
import assert from 'node:assert/strict';
import { toNullableCoordinate } from '../src/features/devices/lib/device-normalizers';
import { formatCoordinateLabel } from '../src/features/devices/components/device-detail-modal/telemetry-insights';

test('nullable device coordinates stay null instead of becoming zero', () => {
  assert.equal(toNullableCoordinate(null), null);
  assert.equal(toNullableCoordinate(undefined), null);
  assert.equal(toNullableCoordinate(''), null);
  assert.equal(formatCoordinateLabel(toNullableCoordinate(null), 106.7), 'Chưa có vị trí');
});

test('device coordinates normalize finite numeric values', () => {
  assert.equal(toNullableCoordinate('10.25'), 10.25);
  assert.equal(toNullableCoordinate(-106.7), -106.7);
});
