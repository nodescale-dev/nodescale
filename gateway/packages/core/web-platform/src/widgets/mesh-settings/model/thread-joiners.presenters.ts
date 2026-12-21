// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * Adding a Thread node by its joining code: the form's rules and the list's words.
 *
 * The gateway is its Thread network's commissioner. An operator gives it a new
 * node's factory EUI-64 and joining code (Thread's PSKd), and the node joins
 * over the mesh; the network key never reaches the console. The code is a
 * secret: the form sends it once and lets it go, and nothing here shows it.
 *
 * The rules are the gateway's (`src/core/gateway/rules/thread_joining.py`),
 * checked here first so a typo is caught before anything is sent.
 */

import { formatTimeRemaining } from '../../../shared/lib/format-time-remaining'
import type {
  AddThreadJoinerApiV1GatewayMeshesRadioJoinersPostData,
  ThreadJoiner,
  ThreadJoinerList,
} from '../../../shared/api/generated/types.gen'
import type { FieldErrors } from './mesh-settings.presenters'

export type JoinerForm = {
  readonly eui64: string
  readonly code: string
  /** How long the node is admitted for, in minutes. */
  readonly minutes: number | ''
}

export const EMPTY_JOINER_FORM: JoinerForm = {
  eui64: '',
  code: '',
  minutes: 10,
}

export const JOINER_MINUTES_MIN = 1
export const JOINER_MINUTES_MAX = 60

const CODE_CHARACTERS = /^[0-9A-HJ-NPR-Y]+$/

/** An EUI-64 as 16 lowercase hex digits, from 16 hex digits with or without `:` or `-` between bytes; `null` if it is not one. */
export function normalizeEui64(text: string): string | null {
  const digits = text.trim().replace(/[:-]/g, '')
  return /^[0-9a-fA-F]{16}$/.test(digits) ? digits.toLowerCase() : null
}

/** What is wrong with each field, by name; empty when the form can be sent. */
export function validateJoinerForm(form: JoinerForm): FieldErrors {
  const errors: Record<string, string> = {}
  if (normalizeEui64(form.eui64) === null) {
    errors.eui64 = '16 hex digits, such as 18b4300000000002'
  }
  const code = form.code.toUpperCase()
  if (code.length < 6 || code.length > 32) {
    errors.code = '6 to 32 characters'
  } else if (!CODE_CHARACTERS.test(code)) {
    errors.code = 'Letters A to Z and digits 0 to 9, never I, O, Q or Z'
  }
  if (
    form.minutes === '' ||
    !Number.isInteger(form.minutes) ||
    form.minutes < JOINER_MINUTES_MIN ||
    form.minutes > JOINER_MINUTES_MAX
  ) {
    errors.minutes = `${JOINER_MINUTES_MIN} to ${JOINER_MINUTES_MAX} minutes`
  }
  return errors
}

export type JoinerAdd =
  AddThreadJoinerApiV1GatewayMeshesRadioJoinersPostData['body']

/** The request body for a valid form. The code goes in upper case, as the node is given it. */
export function toJoinerAdd(form: JoinerForm): JoinerAdd {
  return {
    eui64: normalizeEui64(form.eui64) ?? form.eui64,
    pskd: form.code.toUpperCase(),
    timeoutS: Number(form.minutes) * 60,
  }
}

/** An EUI-64 as people read it: its bytes in upper case, colon separated. */
export function formatEui64(eui64: string): string {
  return (eui64.toUpperCase().match(/.{2}/g) ?? []).join(':')
}

export type JoinerRow = {
  readonly eui64: string
  readonly label: string
  readonly stateLabel: string
  readonly color: string
  readonly detail: string
}

/** One listed node, in words: its EUI-64, its state, and how long it has left or what it joined as. */
export function toJoinerRow(joiner: ThreadJoiner, now: number): JoinerRow {
  const label = formatEui64(joiner.eui64)
  if (joiner.state === 'joined') {
    return {
      eui64: joiner.eui64,
      label,
      stateLabel: 'Joined',
      color: 'green',
      detail: joiner.deviceId
        ? `Registered as ${joiner.deviceId}`
        : 'Registered',
    }
  }
  if (joiner.state === 'expired') {
    return {
      eui64: joiner.eui64,
      label,
      stateLabel: 'Expired',
      color: 'gray',
      detail: 'Its window ended before it joined',
    }
  }
  const left = formatTimeRemaining((joiner.expiresAt.valueOf() - now) / 1000)
  return {
    eui64: joiner.eui64,
    label,
    stateLabel: 'Waiting',
    color: 'blue',
    detail: left
      ? `Admitted for ${left} more`
      : 'Admitted for under a minute more',
  }
}

/** A sentence about the commissioner when it is not admitting the listed nodes, else `null`. */
export function commissionerNotice(list: ThreadJoinerList): string | null {
  const waiting = list.joiners.some(j => j.state === 'pending')
  switch (list.commissioner) {
    case 'unsupported':
      return "This gateway's Thread radio service cannot admit nodes by joining code. Update its openthread image."
    case 'unavailable':
      return 'The Thread radio did not answer. The list may be out of date.'
    case 'disabled':
      return waiting
        ? 'The commissioner is not running, so a waiting node cannot join. Add it again.'
        : null
    default:
      return null
  }
}

/** Whether the list should be read again soon: a node is waiting to join. */
export function hasWaitingJoiner(list: ThreadJoinerList | undefined): boolean {
  return list?.joiners.some(j => j.state === 'pending') ?? false
}
