// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * The mesh settings cards, against a stand-in mesh configuration API: one card
 * per radio, a save that sends what the form says, and the question a new
 * network asks before it strands the radio's nodes.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import userEvent from '@testing-library/user-event'
import { ModalsProvider } from '@mantine/modals'
import type { ReactNode } from 'react'
import {
  axe,
  cleanup,
  renderWithProviders,
  screen,
  within,
} from '@iot/web-platform/shared/test-utils'
import type {
  MeshConfig,
  MeshConfigUpdateResponse,
  ProtocolOption,
} from '../../../shared/api/generated/types.gen'
import {
  MeshBadge,
  MeshConfigApiProvider,
  type MeshConfigApi,
} from '../../../entities/mesh'
import { useAuthStore } from '../../../app/stores/auth-store'
import type { Role } from '../../../shared/lib/roles'
import { MeshSettings } from './mesh-settings'
import { NODE_DEFAULT_WISUN_NAME } from '../model/mesh-settings.presenters'

// The role table for these routes, pinned here so the tests don't lean on
// the generated table's contents.
vi.mock('../../../shared/api/generated/route-roles.gen', () => ({
  ROUTE_ROLES: {
    'PUT /api/v1/gateway/meshes/{radio}': 'owner',
    'PUT /api/v1/gateway/meshes/{radio}/tuning': 'owner',
    'POST /api/v1/gateway/meshes/{radio}/rcp/reset': 'owner',
    'GET /api/v1/gateway/meshes/{radio}/join-string': 'owner',
    'POST /api/v1/gateway/reset-all-mesh-stats': 'owner',
    'GET /api/v1/gateway/meshes/{radio}/joiners': 'viewer',
    'POST /api/v1/gateway/meshes/{radio}/joiners': 'operator',
    'DELETE /api/v1/gateway/meshes/{radio}/joiners/{eui64}': 'operator',
  },
}))

// A running Thread card lists its joining nodes (`thread-joiners.test.tsx`
// covers them); here the gateway has none.
beforeEach(() => {
  vi.stubGlobal(
    'fetch',
    vi.fn(async () => ({
      ok: true,
      status: 200,
      statusText: 'OK',
      json: async () => ({
        meta: { requestId: 'r', timestamp: '2026-12-21T15:00:00Z' },
        data: { mesh: '2p4ghz', commissioner: 'active', joiners: [] },
      }),
    }))
  )
})

function signInAs(role: Role): void {
  useAuthStore.setState({
    user: { username: 'u', displayName: 'u', isAdmin: role === 'owner', role },
    isAuthenticated: true,
  })
}

afterEach(() => {
  cleanup()
  vi.restoreAllMocks()
  vi.unstubAllGlobals()
  useAuthStore.setState({ user: null, isAuthenticated: false })
})

/** The options a gateway serves for its core protocols (`protocolOptions`). */
const WISUN_OPTION: ProtocolOption = {
  id: 'wisun',
  label: 'Wi-SUN',
  mesh: true,
  txPower: { least: -10, default: 20, most: 16.9 },
  nodeWisunPhy: { domain: 'NA', chanPlanId: 1, phyModeId: 3, size: 'MEDIUM' },
}
const THREAD_OPTION: ProtocolOption = {
  id: 'thread',
  label: 'Thread',
  mesh: true,
  txPower: { least: -20, default: 10, most: 10 },
  nodeWisunPhy: null,
}

const TUNING = {
  pollingInterval: 5,
  advertisementInterval: 10,
  offlineTimeout: 30,
  rpcTimeout: 10,
  maxFailedPolls: 3,
}

const WISUN: MeshConfig = {
  radio: 'subghz',
  protocols: ['wisun'],
  protocolOptions: [WISUN_OPTION],
  protocol: 'wisun',
  configurable: true,
  wisun: {
    networkName: 'Lab-Net-1',
    domain: 'NA',
    size: 'MEDIUM',
    chanPlanId: 1,
    phyModeId: 3,
    txPower: null,
    enableLfn: true,
  },
  thread: null,
  antenna: null,
  tuning: TUNING,
  firmware: null,
}

const THREAD_OFF: MeshConfig = {
  radio: '2p4ghz',
  protocols: ['thread'],
  protocolOptions: [THREAD_OPTION],
  protocol: 'off',
  configurable: true,
  wisun: null,
  thread: null,
  antenna: 'internal',
  tuning: TUNING,
  firmware: null,
}

const DATASET = '0e080000000000010000051000112233445566778899aabbccddeeff'

const THREAD_ON: MeshConfig = {
  ...THREAD_OFF,
  protocol: 'thread',
  thread: {
    networkName: 'T',
    channels: [15],
    panId: null,
    networkKeySet: false,
    txPower: null,
  },
}

function fakeApi(meshes: MeshConfig[]): MeshConfigApi & {
  putMesh: ReturnType<typeof vi.fn>
  putTuning: ReturnType<typeof vi.fn>
  getJoinString: ReturnType<typeof vi.fn>
} {
  return {
    getMeshes: vi.fn(async () => ({ meshes })),
    putMesh: vi.fn(
      async (radio: string): Promise<MeshConfigUpdateResponse> => ({
        mesh: meshes.find(m => m.radio === radio)!,
        restarted: ['thread'],
        gatewayRestarting: true,
        message:
          'Saved. The mesh is started; the gateway restarts to apply it and is back within a minute.',
      })
    ),
    putTuning: vi.fn(async () => TUNING),
    getJoinString: vi.fn(async (radio: string) => ({
      mesh: radio,
      joinString: DATASET,
      commands: ['net use thread', `thread join ${DATASET}`, 'sys reboot'],
    })),
  }
}

function renderWith(api: MeshConfigApi, ui: ReactNode = <MeshSettings />) {
  return renderWithProviders(
    <ModalsProvider>
      <MeshConfigApiProvider api={api}>{ui}</MeshConfigApiProvider>
    </ModalsProvider>
  )
}

describe('MeshSettings', () => {
  it('says when the radio could not be flashed with its firmware, and why', async () => {
    const failed: MeshConfig = {
      ...THREAD_OFF,
      firmware: {
        image: 'wp2_mg24_rcp_ot.gbl',
        state: 'failed',
        error: 'no bootloader menu from the coprocessor on /dev/ttyAMA0',
        at: null,
      },
    }
    const { container } = renderWith(fakeApi([WISUN, failed]))

    const card = await screen.findByRole('region', { name: '2.4 GHz Radio' })
    expect(within(card).getByRole('alert')).toHaveTextContent(
      'The radio could not be flashed with wp2_mg24_rcp_ot.gbl: no bootloader menu'
    )
    await axe(container)
  })

  it('shows a card per radio, a radio that is off included', async () => {
    const { container } = renderWith(fakeApi([WISUN, THREAD_OFF]))

    expect(
      await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    ).toBeInTheDocument()
    const off = screen.getByRole('region', { name: '2.4 GHz Radio' })
    expect(
      within(off).getByRole('switch', { name: 'Run a mesh on this radio' })
    ).not.toBeChecked()
    await axe(container)
  })

  it('turns the Thread radio on with its network, and says the gateway restarts', async () => {
    const user = userEvent.setup()
    const api = fakeApi([WISUN, THREAD_OFF])
    renderWith(api)

    const card = await screen.findByRole('region', { name: '2.4 GHz Radio' })
    await user.click(
      within(card).getByRole('switch', { name: 'Run a mesh on this radio' })
    )
    await user.type(
      within(card).getByRole('textbox', { name: /Network name/ }),
      'Lab-Net-1'
    )
    await user.click(
      within(card).getByRole('button', { name: /Apply network settings/ })
    )
    const dialog = await screen.findByRole('dialog', {
      name: 'Apply and restart the Thread border router?',
    })
    expect(dialog).toHaveTextContent('The gateway restarts')
    await user.click(
      within(dialog).getByRole('button', { name: 'Apply and restart' })
    )

    expect(api.putMesh).toHaveBeenCalledWith('2p4ghz', {
      protocol: 'thread',
      thread: {
        networkName: 'Lab-Net-1',
        channels: [15, 20, 25],
        panId: null,
        txPower: null,
      },
      antenna: 'internal',
    })
    expect(
      await within(card).findByText(/the gateway restarts to apply it/)
    ).toHaveTextContent('This page loses its connection to the gateway')
  })

  it('shows a radio running a protocol with no platform mesh with its protocol and antenna only', async () => {
    const acme: MeshConfig = {
      ...THREAD_OFF,
      protocols: ['thread', 'acme'],
      protocolOptions: [
        THREAD_OPTION,
        {
          id: 'acme',
          label: 'Acme',
          mesh: false,
          txPower: null,
          nodeWisunPhy: null,
        },
      ],
      protocol: 'acme',
    }
    renderWith(fakeApi([WISUN, acme]))

    const card = await screen.findByRole('region', { name: '2.4 GHz Radio' })
    expect(within(card).getByLabelText('Runs: Acme')).toBeInTheDocument()
    expect(within(card).getByRole('textbox', { name: 'Protocol' })).toHaveValue(
      'Acme'
    )
    expect(
      within(card).getByRole('textbox', { name: /Antenna/ })
    ).toBeInTheDocument()
    expect(
      within(card).queryByRole('textbox', { name: /Network name/ })
    ).not.toBeInTheDocument()
    expect(
      within(card).queryByRole('textbox', { name: /TX power/ })
    ).not.toBeInTheDocument()
    expect(within(card).queryByText('Mesh tuning')).not.toBeInTheDocument()
  })

  it('offers an antenna only on the radio with a switch, and saves a change to it alone', async () => {
    const user = userEvent.setup()
    const api = fakeApi([WISUN, THREAD_OFF])
    renderWith(api)

    const wisun = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    expect(
      within(wisun).queryByRole('textbox', { name: /Antenna/ })
    ).not.toBeInTheDocument()

    const card = screen.getByRole('region', { name: '2.4 GHz Radio' })
    const antenna = within(card).getByRole('textbox', { name: /Antenna/ })
    expect(antenna).toHaveValue('Internal (on-board)')
    await user.click(antenna)
    await user.click(
      await screen.findByRole('option', { name: 'External (U.FL)' })
    )
    await user.click(
      within(card).getByRole('button', { name: /Apply network settings/ })
    )
    const dialog = await screen.findByRole('dialog', {
      name: 'Save the network settings?',
    })
    await user.click(within(dialog).getByRole('button', { name: 'Save' }))

    expect(api.putMesh).toHaveBeenCalledWith('2p4ghz', {
      protocol: 'off',
      antenna: 'external',
    })
  })

  it('shows Cancel and Apply only once something changes, and cancels back', async () => {
    const user = userEvent.setup()
    renderWith(fakeApi([WISUN, THREAD_OFF]))

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    expect(
      within(card).queryByRole('button', { name: /Apply network settings/ })
    ).not.toBeInTheDocument()
    const name = within(card).getByRole('textbox', { name: /Network name/ })
    await user.clear(name)
    await user.type(name, 'Other')
    await user.click(within(card).getByRole('button', { name: 'Cancel' }))

    expect(name).toHaveValue('Lab-Net-1')
    expect(
      within(card).queryByRole('button', { name: 'Cancel' })
    ).not.toBeInTheDocument()
  })

  it('offers the nodes’ default name on a radio with no Wi-SUN network yet', async () => {
    const noNetwork: MeshConfig = { ...WISUN, protocol: 'off', wisun: null }
    renderWith(fakeApi([noNetwork, THREAD_OFF]))
    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    expect(
      within(card).getByRole('textbox', { name: /Network name/ })
    ).toHaveValue(NODE_DEFAULT_WISUN_NAME)
  })

  it('offers the default name an app gives for its nodes', async () => {
    const noNetwork: MeshConfig = { ...WISUN, protocol: 'off', wisun: null }
    renderWith(
      fakeApi([noNetwork, THREAD_OFF]),
      <MeshSettings nodeDefaultWisunName="Lab-Net-7" />
    )
    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    expect(
      within(card).getByRole('textbox', { name: /Network name/ })
    ).toHaveValue('Lab-Net-7')
  })

  it('warns that a PHY setting off the node firmware strands the nodes', async () => {
    const user = userEvent.setup()
    renderWith(fakeApi([WISUN, THREAD_OFF]))

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    const plan = within(card).getByRole('textbox', { name: /Channel plan ID/ })
    await user.clear(plan)
    await user.type(plan, '2')

    expect(
      within(card).getByText(/Nodes must match the channel plan ID/)
    ).toBeInTheDocument()
  })

  it('resets a card to its defaults without sending anything', async () => {
    const user = userEvent.setup()
    const api = fakeApi([
      { ...WISUN, wisun: { ...WISUN.wisun!, size: 'LARGE' } },
    ])
    renderWith(api)

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    await user.click(
      within(card).getByRole('button', { name: 'Reset to defaults' })
    )

    expect(
      within(card).getByRole('textbox', { name: /Network size/ })
    ).toHaveValue('MEDIUM (100 to 1000 nodes)')
    expect(
      within(card).getByRole('textbox', { name: /Network name/ })
    ).toHaveValue('Lab-Net-1')
    expect(
      within(card).getByRole('button', { name: /Apply network settings/ })
    ).toBeInTheDocument()
    expect(api.putMesh).not.toHaveBeenCalled()
  })

  it('refuses a running radio with no network name, before asking', async () => {
    const user = userEvent.setup()
    const api = fakeApi([WISUN, THREAD_OFF])
    renderWith(api)

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    await user.clear(
      within(card).getByRole('textbox', { name: /Network name/ })
    )
    await user.click(
      within(card).getByRole('button', { name: /Apply network settings/ })
    )

    expect(
      within(card).getByText('From 1 to 32 characters')
    ).toBeInTheDocument()
    expect(api.putMesh).not.toHaveBeenCalled()
  })

  it('asks before a rename, then sends it confirmed', async () => {
    const user = userEvent.setup()
    const api = fakeApi([WISUN, THREAD_OFF])
    renderWith(api)

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    const name = within(card).getByRole('textbox', { name: /Network name/ })
    await user.clear(name)
    await user.type(name, 'Lab-Net-2')
    await user.click(
      within(card).getByRole('button', { name: /Apply network settings/ })
    )

    const dialog = await screen.findByRole('dialog', {
      name: 'Form a new network?',
    })
    expect(dialog).toHaveTextContent(
      'Changing the network name forms a new network'
    )
    expect(dialog).toHaveTextContent(
      'Nodes must match the network name. It is not applied to them'
    )
    expect(api.putMesh).not.toHaveBeenCalled()

    await user.click(
      within(dialog).getByRole('button', { name: 'Form the new network' })
    )
    expect(api.putMesh).toHaveBeenLastCalledWith(
      'subghz',
      expect.objectContaining({ confirmNewNetwork: true })
    )
  })

  it('asks again when the gateway refuses an unconfirmed new network', async () => {
    const user = userEvent.setup()
    const api = fakeApi([WISUN, THREAD_OFF])
    api.putMesh.mockRejectedValueOnce(
      Object.assign(new Error('409 Conflict'), {
        type: 'urn:problem-type:new-network-needs-confirmation',
        detail: 'Changing the Wi-SUN network name forms a new network.',
      })
    )
    renderWith(api)

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    const size = within(card).getByRole('textbox', { name: /Network size/ })
    await user.click(size)
    await user.click(await screen.findByRole('option', { name: /^LARGE/ }))
    await user.click(
      within(card).getByRole('button', { name: /Apply network settings/ })
    )
    await user.click(
      within(
        await screen.findByRole('dialog', {
          name: 'Apply and restart the Wi-SUN border router?',
        })
      ).getByRole('button', { name: 'Apply and restart' })
    )

    const dialog = await screen.findByRole('dialog', {
      name: 'Form a new network?',
    })
    expect(within(card).queryByText(/Not saved/)).not.toBeInTheDocument()
    await user.click(
      within(dialog).getByRole('button', { name: 'Form the new network' })
    )
    expect(api.putMesh).toHaveBeenLastCalledWith(
      'subghz',
      expect.objectContaining({ confirmNewNetwork: true })
    )
  })

  it('shows a radio configured at setup read-only, and its tuning editable', async () => {
    const user = userEvent.setup()
    const api = fakeApi([{ ...WISUN, configurable: false }])
    renderWith(api)

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    expect(within(card).getByText(/^Set at gateway setup/)).toBeInTheDocument()
    expect(
      within(card).getByRole('textbox', { name: /Network name/ })
    ).toBeDisabled()
    expect(
      within(card).queryByRole('button', { name: /Apply network settings/ })
    ).not.toBeInTheDocument()

    const polling = within(card).getByRole('textbox', {
      name: /Pause between poll cycles/,
    })
    await user.clear(polling)
    await user.type(polling, '9')
    await user.click(
      within(card).getByRole('button', { name: 'Save mesh tuning' })
    )
    expect(api.putTuning).toHaveBeenCalledWith(
      'subghz',
      expect.objectContaining({ pollingInterval: 9 })
    )
    expect(
      await within(card).findByText(/Saved\. The mesh polls/)
    ).toBeInTheDocument()
  })

  it('shows a saved size the picker does not offer as the current one, not offered again', async () => {
    const user = userEvent.setup()
    renderWith(
      fakeApi([{ ...WISUN, wisun: { ...WISUN.wisun!, size: 'XLARGE' } }])
    )

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    const size = within(card).getByRole('textbox', { name: /Network size/ })
    expect(size).toHaveValue('XLARGE (current, not offered)')
    await user.click(size)
    const options = await screen.findAllByRole('option')
    expect(options.map(o => o.textContent)).toEqual([
      'XLARGE (current, not offered)',
      'AUTO (adapts to the nodes that join)',
      'SMALL (fewer than 100 nodes)',
      'MEDIUM (100 to 1000 nodes)',
      'LARGE (more than 1000 nodes)',
    ])
    expect(options[0]).toHaveAttribute('data-combobox-disabled', 'true')
    expect(options[1]).not.toHaveAttribute('data-combobox-disabled')
  })

  it('shows the size wsbrd runs on a radio configured at setup, CERT included', async () => {
    renderWith(
      fakeApi([
        {
          ...WISUN,
          configurable: false,
          wisun: { ...WISUN.wisun!, size: 'CERT' },
        },
      ])
    )

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    const size = within(card).getByRole('textbox', { name: /Network size/ })
    expect(size).toHaveValue('CERT (current, not offered)')
    expect(size).toBeDisabled()
  })

  it('offers only the usual sizes when the saved one is among them', async () => {
    const user = userEvent.setup()
    renderWith(fakeApi([WISUN]))

    const card = await screen.findByRole('region', { name: 'Sub-GHz Radio' })
    const size = within(card).getByRole('textbox', { name: /Network size/ })
    expect(size).toHaveValue('MEDIUM (100 to 1000 nodes)')
    await user.click(size)
    const options = await screen.findAllByRole('option')
    expect(options.map(o => o.textContent)).toEqual([
      'AUTO (adapts to the nodes that join)',
      'SMALL (fewer than 100 nodes)',
      'MEDIUM (100 to 1000 nodes)',
      'LARGE (more than 1000 nodes)',
    ])
  })
})

describe('MeshBadge', () => {
  it('names the mesh only when two meshes run', async () => {
    const both = fakeApi([
      WISUN,
      {
        ...THREAD_OFF,
        protocol: 'thread',
        thread: {
          networkName: 'T',
          channels: [15],
          panId: null,
          networkKeySet: false,
          txPower: null,
        },
      },
    ])
    renderWith(both, <MeshBadge mesh="2p4ghz" />)
    expect(await screen.findByLabelText('Mesh: Thread')).toBeInTheDocument()
    cleanup()

    const one = fakeApi([WISUN, THREAD_OFF])
    renderWith(one, <MeshBadge mesh="subghz" />)
    await vi.waitFor(() => expect(one.getMeshes).toHaveBeenCalled())
    await new Promise(resolve => setTimeout(resolve, 0))
    expect(screen.queryByLabelText(/Mesh:/)).not.toBeInTheDocument()
  })

  it('renders nothing with no API provided', () => {
    renderWithProviders(<MeshBadge mesh="subghz" />)
    expect(screen.queryByLabelText(/Mesh:/)).not.toBeInTheDocument()
  })
})

describe('the join string', () => {
  it('is offered to an owner on a Thread mesh only', async () => {
    signInAs('owner')
    renderWith(fakeApi([WISUN, THREAD_ON]))

    const thread = await screen.findByRole('region', { name: '2.4 GHz Radio' })
    expect(
      within(thread).getByRole('button', { name: 'Show join string…' })
    ).toBeInTheDocument()
    const wisun = screen.getByRole('region', { name: 'Sub-GHz Radio' })
    expect(
      within(wisun).queryByRole('button', { name: /join string/ })
    ).not.toBeInTheDocument()
  })

  it('is not offered to an operator', async () => {
    signInAs('operator')
    const api = fakeApi([THREAD_ON])
    renderWith(api)

    await screen.findByRole('region', { name: '2.4 GHz Radio' })
    expect(
      screen.queryByRole('button', { name: /join string/ })
    ).not.toBeInTheDocument()
    expect(api.getJoinString).not.toHaveBeenCalled()
  })

  it('with no role from an older gateway, is offered to an administrator only', async () => {
    const api = fakeApi([THREAD_ON])
    renderWith(api, <MeshSettings isAdmin />)
    expect(
      await screen.findByRole('button', { name: 'Show join string…' })
    ).toBeInTheDocument()
    cleanup()
    renderWith(api, <MeshSettings />)
    await screen.findByRole('region', { name: /2.4 ghz radio/i })
    expect(
      screen.queryByRole('button', { name: /join string/ })
    ).not.toBeInTheDocument()
  })

  it('asks first, then shows the string, the commands and a copy button', async () => {
    const user = userEvent.setup()
    signInAs('owner')
    const api = fakeApi([THREAD_ON])
    renderWith(api)

    await user.click(
      await screen.findByRole('button', { name: 'Show join string…' })
    )
    const dialog = await screen.findByRole('dialog')
    expect(dialog).toHaveTextContent(
      'This string lets a device join your network; treat it like a password'
    )
    expect(api.getJoinString).not.toHaveBeenCalled()
    await user.click(within(dialog).getByRole('button', { name: 'Show' }))

    expect(await screen.findByLabelText('Join string')).toHaveTextContent(
      DATASET
    )
    expect(screen.getByLabelText('Console commands')).toHaveTextContent(
      `thread join ${DATASET}`
    )
    expect(screen.getByRole('button', { name: 'Copy' })).toBeInTheDocument()
    expect(api.getJoinString).toHaveBeenCalledWith('2p4ghz')
    expect(
      screen.getByLabelText('Join string').closest('[data-ph-mask]')
    ).not.toBeNull()

    await user.click(screen.getByRole('button', { name: 'Hide' }))
    expect(screen.queryByLabelText('Join string')).not.toBeInTheDocument()
  })

  it('asks the gateway again each time it is shown', async () => {
    const user = userEvent.setup()
    signInAs('owner')
    const api = fakeApi([THREAD_ON])
    renderWith(api)

    for (let i = 0; i < 2; i++) {
      await user.click(
        await screen.findByRole('button', { name: 'Show join string…' })
      )
      await user.click(
        within(await screen.findByRole('dialog')).getByRole('button', {
          name: 'Show',
        })
      )
      await user.click(await screen.findByRole('button', { name: 'Hide' }))
    }
    expect(api.getJoinString).toHaveBeenCalledTimes(2)
  })

  it("says why when the gateway can't give it", async () => {
    const user = userEvent.setup()
    const api = fakeApi([THREAD_ON])
    api.getJoinString.mockRejectedValue({
      type: 'urn:problem-type:join-string-unavailable',
      detail: 'The Thread radio did not answer. Try again in a minute.',
    })
    signInAs('owner')
    renderWith(api)

    await user.click(
      await screen.findByRole('button', { name: 'Show join string…' })
    )
    await user.click(
      within(await screen.findByRole('dialog')).getByRole('button', {
        name: 'Show',
      })
    )
    expect(
      await screen.findByText(/The join string was not read/)
    ).toHaveTextContent('The Thread radio did not answer')
  })
})

describe('by role', () => {
  const WRITES = [
    'Reset to defaults',
    'Recover radio…',
    'Reset mesh statistics',
    'Show join string…',
    'Add node…',
  ]

  it('shows a viewer the settings, disabled, and none of the actions', async () => {
    signInAs('viewer')
    renderWith(fakeApi([WISUN, THREAD_ON]))

    const wisun = await screen.findByRole('region', { name: /sub-ghz radio/i })
    expect(within(wisun).getByLabelText('Network name')).toBeDisabled()
    expect(within(wisun).getByLabelText('Run a mesh on this radio')).toBeDisabled()
    for (const input of within(wisun).getAllByRole('textbox')) {
      expect(input).toBeDisabled()
    }
    for (const name of WRITES) {
      expect(screen.queryByRole('button', { name })).not.toBeInTheDocument()
    }
    expect(screen.getByTestId('restriction-notice')).toBeInTheDocument()
  })

  it('keeps the owner-only settings from an operator too', async () => {
    signInAs('operator')
    renderWith(fakeApi([WISUN]))

    const wisun = await screen.findByRole('region', { name: /sub-ghz radio/i })
    expect(within(wisun).getByLabelText('Network name')).toBeDisabled()
    expect(
      screen.queryByRole('button', { name: 'Recover radio…' })
    ).not.toBeInTheDocument()
    expect(screen.getByTestId('restriction-notice')).toBeInTheDocument()
  })

  it('gives an owner every setting and action', async () => {
    signInAs('owner')
    renderWith(fakeApi([WISUN, THREAD_ON]))

    const wisun = await screen.findByRole('region', { name: /sub-ghz radio/i })
    expect(within(wisun).getByLabelText('Network name')).toBeEnabled()
    for (const input of within(wisun).getAllByRole('textbox')) {
      expect(input).toBeEnabled()
    }
    for (const name of WRITES) {
      expect(screen.getAllByRole('button', { name }).length).toBeGreaterThan(0)
    }
    expect(screen.queryByTestId('restriction-notice')).not.toBeInTheDocument()
  })
})
