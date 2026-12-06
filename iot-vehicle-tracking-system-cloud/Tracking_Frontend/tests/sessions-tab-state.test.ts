import test from 'node:test';
import assert from 'node:assert/strict';
import { resolveSessionsTabState } from '../src/features/devices/components/device-detail-modal/sessions-tab-state';

test('failed session history is an error state instead of empty history', () => {
  assert.equal(
    resolveSessionsTabState({ isError: true, isLoading: false, sessionCount: 0 }),
    'error',
  );
});

test('failed session refresh stays visible when previously loaded sessions exist', () => {
  assert.equal(
    resolveSessionsTabState({ isError: true, isLoading: false, sessionCount: 1 }),
    'error',
  );
});

test('successful empty session history remains an empty state', () => {
  assert.equal(
    resolveSessionsTabState({ isError: false, isLoading: false, sessionCount: 0 }),
    'empty',
  );
});

test('session loading and populated states remain distinct', () => {
  assert.equal(
    resolveSessionsTabState({ isError: false, isLoading: true, sessionCount: 0 }),
    'loading',
  );
  assert.equal(
    resolveSessionsTabState({ isError: false, isLoading: false, sessionCount: 1 }),
    'content',
  );
});
