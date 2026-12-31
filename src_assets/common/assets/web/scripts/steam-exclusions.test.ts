import assert from 'node:assert/strict';
import test from 'node:test';
import { buildSteamExclusions } from '../utils/steamExclusions.ts';

test('preserves the saved name of a Steam exclusion missing from the catalog', () => {
  const saved = [
    { id: '620', name: 'Portal 2' },
    { id: '220', name: '' },
    { id: '240', name: 'Counter-Strike: Source' },
  ];
  const catalog = new Map([['400', 'Portal']]);
  const draft = new Set(['620', '220', '400']);

  assert.deepEqual(buildSteamExclusions(draft, saved, (id) => catalog.get(id)), [
    { id: '220', name: '' },
    { id: '400', name: 'Portal' },
    { id: '620', name: 'Portal 2' },
  ]);
});
