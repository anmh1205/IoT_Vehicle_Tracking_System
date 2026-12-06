import test from 'node:test';
import assert from 'node:assert/strict';
import { DEFAULT_MAP_VIEWPORT } from '../src/features/map/constants/map-config';
import { useMapStore } from '../src/features/map/store/map-store';

test('focusing the already selected device emits a new map focus request', () => {
  const deviceId = 'TRACKER_001';
  useMapStore.setState({
    positions: new Map([
      [deviceId, { deviceId, lat: 10.5, lon: 106.7 } as any],
    ]),
    selectedDeviceId: null,
    hardMode: 'browse',
    followMode: false,
    mapViewport: DEFAULT_MAP_VIEWPORT,
  });

  try {
    const initialRequestId = useMapStore.getState().focusRequestId;

    useMapStore.getState().focusDevice(deviceId);
    const firstRequestId = useMapStore.getState().focusRequestId;
    assert.equal(useMapStore.getState().selectedDeviceId, deviceId);

    useMapStore.getState().focusDevice(deviceId);

    assert.equal(firstRequestId, initialRequestId + 1);
    assert.equal(useMapStore.getState().focusRequestId, firstRequestId + 1);
    assert.equal(useMapStore.getState().followMode, true);
  } finally {
    useMapStore.setState({
      positions: new Map(),
      selectedDeviceId: null,
      hardMode: 'browse',
      followMode: false,
      mapViewport: DEFAULT_MAP_VIEWPORT,
    });
  }
});
