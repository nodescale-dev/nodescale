// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/** Adding a Thread node by its joining code: Thread's rules, the request, and the list in words. */
import { describe, expect, it } from 'vitest'

import { Timestamp } from '@iot/ui/shared/lib/timestamp'
import type {
  ThreadJoiner,
  ThreadJoinerList,
} from '../../../shared/api/generated/types.gen'
import {
  EMPTY_JOINER_FORM,
  commissionerNotice,
  formatEui64,
  hasWaitingJoiner,
  normalizeEui64,
  toJoinerAdd,
  toJoinerRow,
  validateJoinerForm,
} from './thread-joiners.presenters'

const NOW = Date.parse('2026-12-21T15:00:00Z')

function joiner(overrides: Partial<ThreadJoiner> = {}): ThreadJoiner {
  return {
    eui64: '18b4300000000002',
    addedAt: new Timestamp(NOW - 60_000),
    expiresAt: new Timestamp(NOW + 9 * 60_000),
    state: 'pending',
    deviceId: null,
    ...overrides,
  }
}

describe('normalizeEui64', () => {
  it.each([
    ['18b4300000000002', '18b4300000000002'],
    ['18:B4:30:00:00:00:00:02', '18b4300000000002'],
    [' 18-b4-30-00-00-00-00-02 ', '18b4300000000002'],
  ])('reads %s', (text, expected) => {
    expect(normalizeEui64(text)).toBe(expected)
  })

  it.each([
    '',
    '*',
    '18b430000000000',
    '18b4300000000002ff',
    '18b430000000000g',
  ])('refuses %s', text => {
    expect(normalizeEui64(text)).toBeNull()
  })
})

describe('validateJoinerForm', () => {
  const valid = { eui64: '18b4300000000002', code: 'J01NME', minutes: 10 }

  it('passes a valid form, and lower case codes', () => {
    expect(validateJoinerForm(valid)).toEqual({})
    expect(validateJoinerForm({ ...valid, code: 'j01nme' })).toEqual({})
  })

  it.each([
    [{ eui64: 'nope' }, 'eui64'],
    [{ code: 'J01NM' }, 'code'],
    [{ code: 'A'.repeat(33) }, 'code'],
    [{ code: 'J01NMI' }, 'code'],
    [{ code: 'J01NMO' }, 'code'],
    [{ code: 'J01NMQ' }, 'code'],
    [{ code: 'J01NMZ' }, 'code'],
    [{ code: 'J01 NME' }, 'code'],
    [{ code: 'J01NMÉ' }, 'code'],
    [{ minutes: 0 }, 'minutes'],
    [{ minutes: 61 }, 'minutes'],
    [{ minutes: '' as const }, 'minutes'],
  ])('refuses %o in %s', (change, field) => {
    const errors = validateJoinerForm({ ...valid, ...change })
    expect(Object.keys(errors)).toEqual([field])
  })

  it('starts empty, with a ten minute window', () => {
    expect(EMPTY_JOINER_FORM).toEqual({ eui64: '', code: '', minutes: 10 })
  })
})

describe('toJoinerAdd', () => {
  it('sends the EUI-64 as hex, the code in upper case and the window in seconds', () => {
    expect(
      toJoinerAdd({
        eui64: '18:B4:30:00:00:00:00:02',
        code: 'j01nme',
        minutes: 15,
      })
    ).toEqual({ eui64: '18b4300000000002', pskd: 'J01NME', timeoutS: 900 })
  })
})

describe('toJoinerRow', () => {
  it('says how long a waiting node is admitted for', () => {
    expect(toJoinerRow(joiner(), NOW)).toEqual({
      eui64: '18b4300000000002',
      label: '18:B4:30:00:00:00:00:02',
      stateLabel: 'Waiting',
      color: 'blue',
      detail: 'Admitted for 9m more',
    })
  })

  it('says what a joined node registered as', () => {
    const row = toJoinerRow(
      joiner({ state: 'joined', deviceId: 'AA:BB:CC:DD:EE:FF:00:11' }),
      NOW
    )
    expect(row.stateLabel).toBe('Joined')
    expect(row.detail).toBe('Registered as AA:BB:CC:DD:EE:FF:00:11')
  })

  it('says an expired node missed its window', () => {
    expect(toJoinerRow(joiner({ state: 'expired' }), NOW).stateLabel).toBe(
      'Expired'
    )
  })
})

describe('the commissioner notice', () => {
  const list = (
    commissioner: ThreadJoinerList['commissioner'],
    joiners: ThreadJoiner[] = [joiner()]
  ): ThreadJoinerList => ({ mesh: '2p4ghz', commissioner, joiners })

  it('is quiet while the commissioner runs', () => {
    expect(commissionerNotice(list('active'))).toBeNull()
    expect(commissionerNotice(list('petitioning'))).toBeNull()
  })

  it('says a waiting node must be added again when the commissioner stopped', () => {
    expect(commissionerNotice(list('disabled'))).toMatch(/Add it again/)
    expect(commissionerNotice(list('disabled', []))).toBeNull()
  })

  it('says when the radio cannot admit nodes, or did not answer', () => {
    expect(commissionerNotice(list('unsupported'))).toMatch(/openthread image/)
    expect(commissionerNotice(list('unavailable'))).toMatch(/did not answer/)
  })
})

describe('hasWaitingJoiner', () => {
  it('is true only while a node waits', () => {
    const base = { mesh: '2p4ghz', commissioner: 'active' as const }
    expect(hasWaitingJoiner(undefined)).toBe(false)
    expect(
      hasWaitingJoiner({ ...base, joiners: [joiner({ state: 'joined' })] })
    ).toBe(false)
    expect(hasWaitingJoiner({ ...base, joiners: [joiner()] })).toBe(true)
  })
})

describe('formatEui64', () => {
  it('reads as upper case bytes', () => {
    expect(formatEui64('18b4300000000002')).toBe('18:B4:30:00:00:00:00:02')
  })
})
