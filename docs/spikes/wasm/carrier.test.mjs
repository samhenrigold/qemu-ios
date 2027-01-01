import assert from 'node:assert/strict';
import test from 'node:test';
import { barsOf, carrierOK, numberOK, Sent, textOK } from './carrier.mjs';

test('the modem\'s first signal, between two steps, is five bars, and none is none', () => {
  assert.deepEqual([-59, -63, -64, -103, -113, -120].map(barsOf), [5, 5, 4, 1, 0, 0]);
});

test('what the modem would refuse is not sent', () => {
  assert.deepEqual(['Light Touch', 'é'.repeat(16), 'é'.repeat(17), 'a"b', ''].map(carrierOK), [true, true, false, false, false]);
  assert.deepEqual(['+15555550100', '911', '', '+', '1 2', '1'.repeat(21)].map(numberOK), [true, true, false, false, false, false]);
  assert.deepEqual(['a\nb|c', '', 'x'.repeat(160), 'x'.repeat(161)].map(textOK), [true, false, true, false]);
});

test('a text the iPhone sent before the page looked is not news, the next one is, with a bar in it too', () => {
  const sent = new Sent(), at = (count, last) => sent.read({ 'mo-sms-count': count, 'last-mo-sms': last });
  assert.equal(at(3, '+1|old'), false);
  assert.equal(at(4, '+2|a|b'), true);
  assert.equal(at(4, '+2|a|b'), false);
  assert.deepEqual(sent.texts, [{ number: '+2', text: 'a|b' }]);
});
