// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * A Thread mesh's joining nodes, against a stubbed gateway: the list and its
 * states, Add node (which sends the joining code once and never shows it),
 * Remove, and who is offered what.
 */
import { afterEach, describe, expect, it, vi } from 'vitest'
import userEvent from '@testing-library/user-event'
import {
  axe,
  cleanup,
  renderWithProviders,
  screen,
  waitFor,
  within,
} from '@iot/web-platform/shared/test-utils'
import { useAuthStore } from '../../../app/stores/auth-store'
import type { Role } from '../../../shared/lib/roles'
import { ThreadJoiners } from './thread-joiners'

vi.mock('../../../shared/api/generated/route-roles.gen', () => ({
  ROUTE_ROLES: {
    'GET /api/v1/gateway/meshes/{radio}/joiners': 'viewer',
    'POST /api/v1/gateway/meshes/{radio}/joiners': 'operator',
    'DELETE /api/v1/gateway/meshes/{radio}/joiners/{eui64}': 'operator',
  },
}))

const CODE = 'J01NME'
const EUI64 = '18b4300000000002'
const LIST_PATH = '/gateway/meshes/2p4ghz/joiners'

function signInAs(role: Role): void {
  useAuthStore.setState({
    user: { username: 'u', displayName: 'u', isAdmin: role === 'owner', role },
    isAuthenticated: true,
  })
}

afterEach(() => {
  cleanup()
  vi.unstubAllGlobals()
  useAuthStore.setState({ user: null, isAuthenticated: false })
})

type Joiner = {
  eui64: string
  addedAt: string
  expiresAt: string
  state: 'pending' | 'joined' | 'expired'
  deviceId: string | null
}

function pending(eui64: string = EUI64): Joiner {
  const now = Date.now()
  return {
    eui64,
    addedAt: new Date(now).toISOString(),
    expiresAt: new Date(now + 10 * 60_000 - 1000).toISOString(),
    state: 'pending',
    deviceId: null,
  }
}

/** A gateway whose commissioner keeps its list in memory, as the real one does. */
function stubGateway(
  options: {
    commissioner?: string
    joiners?: Joiner[]
    addProblem?: { status: number; detail: string }
  } = {}
) {
  let joiners = [...(options.joiners ?? [])]
  const sent: Array<{ method: string; path: string; body: unknown }> = []
  const reply = (status: number, body: unknown) =>
    Promise.resolve({
      ok: status >= 200 && status < 300,
      status,
      statusText: 'x',
      headers: new Headers({ 'content-type': 'application/json' }),
      json: () => Promise.resolve(body),
      text: () => Promise.resolve(JSON.stringify(body)),
    })
  const envelope = (data: unknown) => ({
    meta: { requestId: 'r', timestamp: new Date().toISOString() },
    data,
  })
  const fetchMock = vi.fn((url: string, init?: RequestInit) => {
    const path = url.replace(/^.*\/api\/v1/, '')
    const method = (init?.method ?? 'GET').toUpperCase()
    const body: unknown =
      typeof init?.body === 'string' ? JSON.parse(init.body) : undefined
    sent.push({ method, path, body })
    if (method === 'GET' && path === LIST_PATH) {
      return reply(
        200,
        envelope({
          mesh: '2p4ghz',
          commissioner: options.commissioner ?? 'active',
          joiners,
        })
      )
    }
    if (method === 'POST' && path === LIST_PATH) {
      if (options.addProblem) {
        return reply(options.addProblem.status, {
          type: 'urn:problem-type:commissioner-full',
          title: 'Commissioner Refused',
          status: options.addProblem.status,
          detail: options.addProblem.detail,
        })
      }
      const added = pending((body as { eui64: string }).eui64)
      joiners = [added, ...joiners.filter(j => j.eui64 !== added.eui64)]
      return reply(201, envelope(added))
    }
    if (method === 'DELETE' && path.startsWith(`${LIST_PATH}/`)) {
      const eui64 = decodeURIComponent(path.slice(LIST_PATH.length + 1))
      joiners = joiners.filter(j => j.eui64 !== eui64)
      return reply(200, envelope({ mesh: '2p4ghz', eui64, wasListed: true }))
    }
    return reply(404, { title: 'Not Found', status: 404, detail: 'no route' })
  })
  vi.stubGlobal('fetch', fetchMock)
  return { fetchMock, sent }
}

function render() {
  return renderWithProviders(<ThreadJoiners radio="2p4ghz" />)
}

describe('ThreadJoiners', () => {
  it('lists each node with its state', async () => {
    signInAs('operator')
    stubGateway({
      joiners: [
        pending(),
        {
          ...pending('18b4300000000003'),
          state: 'joined',
          deviceId: 'AA:BB:CC:DD:EE:FF:00:11',
        },
        { ...pending('18b4300000000004'), state: 'expired' },
      ],
    })
    const { container } = render()

    const list = await screen.findByRole('list', { name: 'Joining nodes' })
    const rows = within(list).getAllByRole('listitem')
    expect(rows).toHaveLength(3)
    expect(rows[0]).toHaveTextContent('18:B4:30:00:00:00:00:02')
    expect(rows[0]).toHaveTextContent('Waiting')
    expect(rows[0]).toHaveTextContent('Admitted for 9m more')
    expect(rows[1]).toHaveTextContent('Joined')
    expect(rows[1]).toHaveTextContent('Registered as AA:BB:CC:DD:EE:FF:00:11')
    expect(rows[2]).toHaveTextContent('Expired')
    await axe(container)
  })

  it('adds a node, sends its code once, and never shows it', async () => {
    const user = userEvent.setup()
    signInAs('operator')
    const { sent } = stubGateway()
    const { container } = render()

    await user.click(await screen.findByRole('button', { name: 'Add node…' }))
    const dialog = await screen.findByRole('dialog', {
      name: 'Add a Thread node',
    })
    await user.type(
      within(dialog).getByLabelText(/EUI-64/),
      '18:B4:30:00:00:00:00:02'
    )
    const code = within(dialog).getByLabelText(/Joining code/)
    expect(code).toHaveAttribute('type', 'password')
    await user.type(code, CODE.toLowerCase())
    await user.click(within(dialog).getByRole('button', { name: 'Add node' }))

    await waitFor(() =>
      expect(screen.queryByRole('dialog')).not.toBeInTheDocument()
    )
    expect(sent.filter(s => s.method === 'POST')).toEqual([
      {
        method: 'POST',
        path: LIST_PATH,
        body: { eui64: EUI64, pskd: CODE, timeoutS: 600 },
      },
    ])
    const list = await screen.findByRole('list', { name: 'Joining nodes' })
    expect(list).toHaveTextContent('18:B4:30:00:00:00:00:02')
    expect(container).not.toHaveTextContent(CODE)
    expect(document.body.innerHTML).not.toContain(CODE)

    // Opened again, the form is empty: the code is not kept.
    await user.click(screen.getByRole('button', { name: 'Add node…' }))
    const again = await screen.findByRole('dialog', {
      name: 'Add a Thread node',
    })
    expect(within(again).getByLabelText(/Joining code/)).toHaveValue('')
  })

  it('checks the form before sending anything', async () => {
    const user = userEvent.setup()
    signInAs('operator')
    const { sent } = stubGateway()
    render()

    await user.click(await screen.findByRole('button', { name: 'Add node…' }))
    const dialog = await screen.findByRole('dialog', {
      name: 'Add a Thread node',
    })
    await user.type(within(dialog).getByLabelText(/EUI-64/), 'not-an-eui')
    await user.type(within(dialog).getByLabelText(/Joining code/), 'J01NMZ')
    await user.click(within(dialog).getByRole('button', { name: 'Add node' }))

    expect(
      within(dialog).getByText('16 hex digits, such as 18b4300000000002')
    ).toBeInTheDocument()
    expect(
      within(dialog).getByText(
        'Letters A to Z and digits 0 to 9, never I, O, Q or Z'
      )
    ).toBeInTheDocument()
    expect(sent.filter(s => s.method === 'POST')).toEqual([])
  })

  it('says why the gateway refused, and keeps the dialog open', async () => {
    const user = userEvent.setup()
    signInAs('operator')
    stubGateway({
      addProblem: {
        status: 409,
        detail: 'The commissioner holds as many nodes as it can.',
      },
    })
    render()

    await user.click(await screen.findByRole('button', { name: 'Add node…' }))
    const dialog = await screen.findByRole('dialog', {
      name: 'Add a Thread node',
    })
    await user.type(within(dialog).getByLabelText(/EUI-64/), EUI64)
    await user.type(within(dialog).getByLabelText(/Joining code/), CODE)
    await user.click(within(dialog).getByRole('button', { name: 'Add node' }))

    expect(await within(dialog).findByRole('alert')).toHaveTextContent(
      'The node was not added: The commissioner holds as many nodes as it can.'
    )
  })

  it('removes a node', async () => {
    const user = userEvent.setup()
    signInAs('operator')
    const { sent } = stubGateway({ joiners: [pending()] })
    render()

    await user.click(
      await screen.findByRole('button', {
        name: 'Remove 18:B4:30:00:00:00:00:02',
      })
    )
    await waitFor(() =>
      expect(sent.some(s => s.method === 'DELETE')).toBe(true)
    )
    expect(sent.find(s => s.method === 'DELETE')?.path).toBe(
      `${LIST_PATH}/${EUI64}`
    )
    await waitFor(() =>
      expect(
        screen.queryByRole('list', { name: 'Joining nodes' })
      ).not.toBeInTheDocument()
    )
  })

  it('says a waiting node must be added again when the commissioner stopped', async () => {
    signInAs('operator')
    stubGateway({ commissioner: 'disabled', joiners: [pending()] })
    render()

    expect(
      await screen.findByText(/The commissioner is not running/)
    ).toBeInTheDocument()
  })

  it('shows a viewer the list, with no way to add or remove', async () => {
    signInAs('viewer')
    stubGateway({ joiners: [pending()] })
    render()

    await screen.findByRole('list', { name: 'Joining nodes' })
    expect(
      screen.queryByRole('button', { name: 'Add node…' })
    ).not.toBeInTheDocument()
    expect(
      screen.queryByRole('button', { name: /Remove/ })
    ).not.toBeInTheDocument()
  })
})
