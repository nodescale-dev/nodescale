// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * MeshSettings: one card per radio.
 *
 * A gateway runs a mesh per radio, and nothing is common to two meshes. Each
 * card has what the radio runs (an enable switch, and its protocol when it can
 * run more than one) with that protocol's network settings, and the radio's
 * antenna where it has a switch, saved to the radio's file and applied by
 * restarting its border router, after a confirmation that says what restarts;
 * the mesh's tuning (the gateway's polling, the same for every protocol),
 * saved and applied at once; and the RCP's status, with the restart that
 * recovers a mesh that stopped answering, changing no settings; on a Thread
 * mesh, the nodes its commissioner admits by joining code (Add node, for an
 * operator), and the join string a node joins it with. Each form has
 * a Cancel that puts back what is saved. A radio that is off still has a card,
 * so it can be turned on here. A radio running a protocol with no platform
 * mesh (one a module adds) shows the protocol select and its antenna only:
 * it has no network settings, tuning or border router here. Product-neutral:
 * every product's settings page mounts it, under the app's
 * `MeshConfigApiProvider` (`entities/mesh`). Every control here is offered
 * only to a role the gateway lets make that change (`useRoleMayDo`); a role
 * below it sees the settings, disabled, and no actions.
 */

import {
  Alert,
  Badge,
  Button,
  Checkbox,
  Code,
  CopyButton,
  Divider,
  Group,
  NumberInput,
  PasswordInput,
  Select,
  SimpleGrid,
  Skeleton,
  Stack,
  Switch,
  Text,
  TextInput,
  Title,
  useMantineTheme,
} from '@mantine/core'
import {
  IconAlertCircle,
  IconAlertTriangle,
  IconAntenna,
  IconChartBar,
  IconCheck,
  IconCopy,
  IconInfoCircle,
} from '@tabler/icons-react'
import { useCallback, useEffect, useState } from 'react'

import { modals } from '@mantine/modals'
import { BaseCard } from '@iot/ui/atoms'
import { useAccentColor } from '@iot/ui/theme'
import { TELEMETRY_MASK_ATTR } from '@iot/ui/shared/lib/telemetry-mask'
import { problemOf, useMeshes } from '../../../entities/mesh'
import {
  useRole,
  useRoleMayDo,
  roleMayDo,
  type RoleOperation,
} from '../../../shared/lib/roles'
import { RestrictionNotice } from '../../../shared/ui/restriction-notice'
import type {
  MeshConfig,
  MeshConfigUpdateResponse,
  TxPowerGuide,
} from '../../../shared/api/generated/types.gen'
import {
  useJoinString,
  useUpdateMesh,
  useUpdateMeshTuning,
  useResetMeshStatistics,
  useRestartRadio,
} from '../api/mesh-settings.mutations'
import { useGatewayStatus } from '../../../shared/lib/dashboard.queries'
import { useConfiguredWisunName } from '../api/wisun-name.queries'
import {
  MESH_LINK_LABEL,
  isMeshTechnologyProtocol,
  meshLinkStatus,
} from '../../../shared/lib/mesh-protocol'
import {
  ANTENNA_OPTIONS,
  NEW_NETWORK_PROBLEM,
  NODE_DEFAULT_WISUN_NAME,
  TUNING_FIELDS,
  wisunSizeOptions,
  domainOptions,
  DEFAULT_TUNING,
  newNetworkChanges,
  nodeWisunPhy,
  nodeWarnings,
  sameNetworkForm,
  toApplyConfirmation,
  toDefaultNetworkForm,
  toTxPowerShown,
  txPowerGuide,
  txPowerRange,
  toMeshCardViewModel,
  toMeshConfigUpdate,
  toMeshNetworkForm,
  toRadioFirmwareNotice,
  validateMeshNetworkForm,
  validateMeshTuningForm,
  type Antenna,
  type FieldErrors,
  type MeshCardViewModel,
  type MeshNetworkForm,
  type MeshTuningForm,
  type WisunSize,
} from '../model/mesh-settings.presenters'
import styles from './mesh-settings.module.css'
import { ActionRow } from './action-row'
import { ThreadJoiners } from './thread-joiners'

// Fields pair up only from 62em: on a tablet held upright the card is too
// narrow for two descriptions side by side, and a select's value (Network
// size) would be cut short.
/** A card title in Title Case: "Sub-GHz radio" heads its card "Sub-GHz Radio".
 *  The label stays as it is wherever it reads inside a sentence. */
function cardTitle(label: string): string {
  return label.replace(
    /(^|\s)(\p{Ll})/gu,
    (_, gap: string, c: string) => gap + c.toUpperCase()
  )
}

const FIELD_COLUMNS = { base: 1, md: 2 } as const

const CONFIGURE_MESH: RoleOperation = 'PUT /api/v1/gateway/meshes/{radio}'
const TUNE_MESH: RoleOperation = 'PUT /api/v1/gateway/meshes/{radio}/tuning'
const RESET_RCP: RoleOperation = 'POST /api/v1/gateway/meshes/{radio}/rcp/reset'
const READ_JOIN_STRING: RoleOperation =
  'GET /api/v1/gateway/meshes/{radio}/join-string'
const RESET_MESH_STATS: RoleOperation =
  'POST /api/v1/gateway/reset-all-mesh-stats'

/** A NumberInput's value as the form holds it: a number, or empty. */
function asNumber(value: number | string): number | '' {
  return typeof value === 'number' ? value : value === '' ? '' : Number(value)
}

export function MeshSettings({
  isAdmin = false,
  nodeDefaultWisunName = NODE_DEFAULT_WISUN_NAME,
}: {
  /**
   * Whether the signed-in user is an administrator, as the app reads it. Only
   * consulted when the gateway sends no role (an older gateway): the join
   * string is then offered to an administrator only, as before roles.
   * @deprecated The role decides; drop this once every gateway sends one.
   */
  readonly isAdmin?: boolean
  /**
   * The Wi-SUN name the app's nodes join until given another, offered on a
   * radio that holds no Wi-SUN network yet: the node core's default unless
   * the app's node images name their own.
   */
  readonly nodeDefaultWisunName?: string
} = {}): React.ReactElement {
  const { data, isLoading, error, refetch } = useMeshes()
  const role = useRole()
  const mayReadJoinString =
    role === null ? isAdmin : roleMayDo(role, READ_JOIN_STRING)
  const handleRefetch = useCallback(() => refetch(), [refetch])

  if (error && !isLoading) {
    return (
      <Alert
        color="red"
        title="Unable to load the mesh settings"
        icon={<IconAlertCircle size={16} aria-hidden="true" />}
      >
        <Stack gap="sm">
          <Text size="sm">{problemOf(error).detail}</Text>
          <Button
            size="sm"
            variant="adaptive"
            color="red"
            onClick={handleRefetch}
          >
            Try again
          </Button>
        </Stack>
      </Alert>
    )
  }

  if (isLoading || !data) {
    return (
      <Stack gap="md" data-testid="mesh-settings-loading">
        <Skeleton height={220} />
        <Skeleton height={220} />
      </Stack>
    )
  }

  return (
    <Stack gap="md">
      <RestrictionNotice operation={CONFIGURE_MESH} />
      {data.meshes.map(mesh => (
        <MeshRadioCard
          key={mesh.radio}
          mesh={mesh}
          mayReadJoinString={mayReadJoinString}
          nodeDefaultWisunName={nodeDefaultWisunName}
        />
      ))}
      <MeshStatisticsCard />
    </Stack>
  )
}

function MeshRadioCard({
  mesh,
  mayReadJoinString,
  nodeDefaultWisunName,
}: {
  readonly mesh: MeshConfig
  readonly mayReadJoinString: boolean
  readonly nodeDefaultWisunName: string
}): React.ReactElement {
  const vm = toMeshCardViewModel(mesh)
  const mayConfigure = useRoleMayDo(CONFIGURE_MESH)
  const mayTune = useRoleMayDo(TUNE_MESH)
  const headingId = `mesh-settings-${mesh.radio}`
  // Counts presses of "Reset to defaults": each form fills in its defaults
  // when it changes, and nothing is sent until the form is applied.
  const [resetSignal, setResetSignal] = useState(0)
  const { primaryColor } = useMantineTheme()
  const accent = useAccentColor()
  return (
    <BaseCard component="section" aria-labelledby={headingId}>
      <Stack gap="md">
        {/* The same heading as every other Settings card: an icon in the
            console's colour and the section title size. */}
        <Group gap="xs" wrap="wrap" align="center">
          <IconAntenna
            size={22}
            color={`var(--mantine-color-${primaryColor}-filled)`}
            aria-hidden="true"
          />
          <Title order={3} id={headingId}>
            {cardTitle(vm.radioLabel)}
          </Title>
          <Badge
            variant="light"
            color={vm.runningLabel === 'Off' ? 'gray' : accent}
            aria-label={`Runs: ${vm.runningLabel}`}
          >
            {vm.runningLabel}
          </Badge>
          {(mayConfigure || mayTune) && (
            <Button
              variant="subtle"
              size="xs"
              ml="auto"
              onClick={() => setResetSignal(n => n + 1)}
              title="Fills in the default settings. Nothing changes until you apply or save them."
            >
              Reset to defaults
            </Button>
          )}
        </Group>
        <MeshNetworkSettings
          mesh={mesh}
          vm={vm}
          resetSignal={resetSignal}
          nodeDefaultWisunName={nodeDefaultWisunName}
          mayConfigure={mayConfigure}
        />
        <RadioFirmwareStatus firmware={mesh.firmware} />
        {vm.hasTuning && (
          <>
            <Divider />
            <MeshTuningSettings
              mesh={mesh}
              resetSignal={resetSignal}
              mayTune={mayTune}
            />
          </>
        )}
        {vm.runningLabel !== 'Off' && vm.hasTuning && (
          <>
            <Divider />
            <RadioStatus radio={mesh.radio} protocolLabel={vm.title} />
          </>
        )}
        {vm.runningLabel !== 'Off' && mesh.protocol === 'thread' && (
          <>
            <Divider />
            <ThreadJoiners radio={mesh.radio} />
          </>
        )}
        {mayReadJoinString && mesh.protocol === 'thread' && (
          <>
            <Divider />
            <JoinString radio={mesh.radio} />
          </>
        )}
      </Stack>
    </BaseCard>
  )
}

// ============================================================================
// The radio's firmware
// ============================================================================

/**
 * What the host last flashed the radio with, where it flashes each radio with
 * the image its protocol needs: a line, or an alert while it flashes or after
 * a failed flash.
 */
function RadioFirmwareStatus({
  firmware,
}: {
  readonly firmware: MeshConfig['firmware']
}): React.ReactElement | null {
  const notice = toRadioFirmwareNotice(firmware)
  if (!notice) return null
  if (notice.tone === 'quiet') {
    return (
      <Text size="xs" c="dimmed">
        {notice.text}
      </Text>
    )
  }
  const error = notice.tone === 'error'
  return (
    <Alert
      color={error ? 'red' : 'blue'}
      icon={
        error ? (
          <IconAlertCircle size={16} aria-hidden="true" />
        ) : (
          <IconInfoCircle size={16} aria-hidden="true" />
        )
      }
    >
      {notice.text}
    </Alert>
  )
}

// ============================================================================
// The radio's network
// ============================================================================

function savedMessage(result: MeshConfigUpdateResponse): string {
  return result.gatewayRestarting
    ? `${result.message} This page loses its connection to the gateway until then.`
    : result.message
}

function isNewNetworkProblem(error: unknown): boolean {
  return problemOf(error).type === NEW_NETWORK_PROBLEM
}

function MeshNetworkSettings({
  mesh,
  vm,
  resetSignal,
  nodeDefaultWisunName,
  mayConfigure,
}: {
  readonly mesh: MeshConfig
  readonly vm: MeshCardViewModel
  readonly resetSignal: number
  readonly nodeDefaultWisunName: string
  /** Whether the signed-in role may change what the radio runs. */
  readonly mayConfigure: boolean
}): React.ReactElement {
  const mutation = useUpdateMesh(mesh.radio)
  // Set when the gateway was set up: not changeable here, whatever the role.
  const setupOnly = !vm.configurable
  const setupWisunName = useConfiguredWisunName(
    mesh.radio,
    setupOnly && mesh.protocol === 'wisun' && !mesh.wisun?.networkName
  )
  const [form, setForm] = useState<MeshNetworkForm>(() =>
    toMeshNetworkForm(mesh, setupWisunName, nodeDefaultWisunName)
  )
  const [errors, setErrors] = useState<FieldErrors>({})
  const [saved, setSaved] = useState<string | null>(null)

  const revert = useCallback(() => {
    setForm(toMeshNetworkForm(mesh, setupWisunName, nodeDefaultWisunName))
    setErrors({})
  }, [mesh, setupWisunName, nodeDefaultWisunName])

  useEffect(revert, [revert])

  // A radio set at gateway setup, or a role that may not change it, reads
  // its settings with every field disabled and no Apply.
  const readOnly = setupOnly || !mayConfigure

  useEffect(() => {
    if (resetSignal > 0 && !readOnly) {
      setForm(f => toDefaultNetworkForm(f, mesh))
    }
  }, [resetSignal, readOnly, mesh])

  // Changed from what is saved: the buttons that apply or cancel it show.
  const dirty = !sameNetworkForm(
    form,
    toMeshNetworkForm(mesh, setupWisunName, nodeDefaultWisunName)
  )
  const warnings = nodeWarnings(mesh, form)
  const nodePhy = nodeWisunPhy(mesh)
  const builtIn = (value: string | number | undefined): string | undefined =>
    value === undefined ? undefined : `Built into the node firmware: ${value}`

  const update = useCallback(
    (change: (f: MeshNetworkForm) => MeshNetworkForm) => setForm(change),
    []
  )
  const setWisun = <K extends keyof MeshNetworkForm['wisun']>(
    key: K,
    value: MeshNetworkForm['wisun'][K]
  ) => update(f => ({ ...f, wisun: { ...f.wisun, [key]: value } }))
  const setThread = <K extends keyof MeshNetworkForm['thread']>(
    key: K,
    value: MeshNetworkForm['thread'][K]
  ) => update(f => ({ ...f, thread: { ...f.thread, [key]: value } }))

  const send = useCallback(
    async (values: MeshNetworkForm, confirmNewNetwork: boolean) => {
      setSaved(null)
      try {
        const result = await mutation.mutateAsync(
          toMeshConfigUpdate(values, confirmNewNetwork)
        )
        setSaved(savedMessage(result))
      } catch (err) {
        if (!isNewNetworkProblem(err)) return
        const changes = newNetworkChanges(mesh, values)
        const what =
          changes.length > 0
            ? `Changing the ${changes.join(' and ')} forms a new network.`
            : 'This change forms a new network.'
        modals.openConfirmModal({
          title: 'Form a new network?',
          children: (
            <Text size="sm">
              {what} The radio's stored network is cleared. Nodes must match it,
              and it is not applied to them: each node must be set to match
              separately.
            </Text>
          ),
          labels: { confirm: 'Form the new network', cancel: 'Cancel' },
          confirmProps: { color: 'yellow' },
          centered: true,
          onConfirm: () => void send(values, true),
        })
      }
    },
    [mutation, mesh]
  )

  const onSubmit = (event: React.FormEvent) => {
    event.preventDefault()
    const found = validateMeshNetworkForm(form, mesh)
    setErrors(found)
    if (Object.keys(found).length > 0) return
    const values = form
    const ask = toApplyConfirmation(mesh, values)
    modals.openConfirmModal({
      title: ask.title,
      children: (
        <Stack gap="xs">
          {ask.lines.map(line => (
            <Text size="sm" key={line}>
              {line}
            </Text>
          ))}
        </Stack>
      ),
      labels: { confirm: ask.confirmLabel, cancel: 'Cancel' },
      confirmProps: { color: ask.color },
      centered: true,
      onConfirm: () => void send(values, ask.confirmNewNetwork),
    })
  }

  const shownError =
    mutation.error && !isNewNetworkProblem(mutation.error)
      ? mutation.error
      : null

  return (
    <form onSubmit={onSubmit} noValidate>
      <Stack gap="md">
        {setupOnly && (
          <Text size="sm" c="dimmed">
            Set at gateway setup, so these can&apos;t be changed here. The mesh
            tuning below can.
          </Text>
        )}

        <Switch
          label="Run a mesh on this radio"
          checked={form.enabled}
          onChange={e => {
            const enabled = e.currentTarget.checked
            update(f => ({ ...f, enabled }))
          }}
          disabled={readOnly}
        />
        <SimpleGrid
          cols={FIELD_COLUMNS}
          verticalSpacing={0}
          className={styles['pairs']}
        >
          <Select
            label="Protocol"
            data={vm.protocolOptions.map(o => ({ ...o }))}
            value={form.protocol}
            onChange={v =>
              v &&
              update(f => ({
                ...f,
                protocol: v as MeshNetworkForm['protocol'],
              }))
            }
            disabled={readOnly}
            allowDeselect={false}
          />
          {form.antenna !== null && (
            <Select
              label="Antenna"
              data={ANTENNA_OPTIONS.map(o => ({ ...o }))}
              value={form.antenna}
              onChange={v =>
                v && update(f => ({ ...f, antenna: v as Antenna }))
              }
              allowDeselect={false}
              disabled={readOnly}
            />
          )}
          {isMeshTechnologyProtocol(form.protocol) && (
            <TxPowerInput
              guide={txPowerGuide(mesh, form.protocol)}
              value={
                form.protocol === 'wisun'
                  ? form.wisun.txPower
                  : form.thread.txPower
              }
              onChange={v =>
                form.protocol === 'wisun'
                  ? setWisun('txPower', v)
                  : setThread('txPower', v)
              }
              error={errors[`${form.protocol}.txPower`]}
              disabled={readOnly}
            />
          )}
        </SimpleGrid>
        {isMeshTechnologyProtocol(form.protocol) && (
          <Text size="sm" fw={600}>
            {vm.protocolOptions.find(o => o.value === form.protocol)?.label ??
              vm.title}{' '}
            network
          </Text>
        )}

        {form.protocol === 'wisun' && (
          <SimpleGrid
            cols={FIELD_COLUMNS}
            verticalSpacing={0}
            className={styles['pairs']}
          >
            <TextInput
              label="Network name"
              description="The name the nodes join by. Each node holds its own copy: changing it here does not change the nodes."
              value={form.wisun.networkName}
              onChange={e => setWisun('networkName', e.currentTarget.value)}
              error={errors['wisun.networkName']}
              disabled={readOnly}
            />
            <Select
              label="Regulatory domain"
              description={builtIn(nodePhy?.domain)}
              data={domainOptions(mesh.wisun?.domain ?? '')}
              value={form.wisun.domain}
              onChange={v => v && setWisun('domain', v)}
              error={errors['wisun.domain']}
              allowDeselect={false}
              disabled={readOnly}
            />
            <Select
              label="Network size"
              description={
                nodePhy
                  ? `The border router's own timings. The nodes keep their built-in ${nodePhy.size}: the two need not match.`
                  : "The border router's own timings. The nodes keep their own: the two need not match."
              }
              data={wisunSizeOptions(mesh.wisun?.size).map(o => ({ ...o }))}
              value={form.wisun.size}
              onChange={v => v && setWisun('size', v as WisunSize)}
              allowDeselect={false}
              disabled={readOnly}
            />
            <NumberInput
              label="Channel plan ID"
              description={builtIn(nodePhy?.chanPlanId)}
              min={0}
              max={255}
              value={form.wisun.chanPlanId}
              onChange={v => setWisun('chanPlanId', asNumber(v))}
              error={errors['wisun.chanPlanId']}
              disabled={readOnly}
            />
            <NumberInput
              label="PHY mode ID"
              description={builtIn(nodePhy?.phyModeId)}
              min={1}
              max={255}
              value={form.wisun.phyModeId}
              onChange={v => setWisun('phyModeId', asNumber(v))}
              error={errors['wisun.phyModeId']}
              disabled={readOnly}
            />
          </SimpleGrid>
        )}
        {form.protocol === 'thread' && (
          <SimpleGrid
            cols={FIELD_COLUMNS}
            verticalSpacing={0}
            className={styles['pairs']}
          >
            <TextInput
              label="Network name"
              description="The name the nodes join by, at most 16 characters. Each node holds its own copy: changing it here does not change the nodes."
              value={form.thread.networkName}
              onChange={e => setThread('networkName', e.currentTarget.value)}
              error={errors['thread.networkName']}
              disabled={readOnly}
            />
            <TextInput
              label="Channels"
              description="The network forms on the quietest of these. Nodes scan every channel, so any choice reaches them."
              value={form.thread.channels}
              onChange={e => setThread('channels', e.currentTarget.value)}
              error={errors['thread.channels']}
              disabled={readOnly}
            />
            <TextInput
              label="PAN ID"
              description="Hex, such as 0x1234. Empty: a random one"
              value={form.thread.panId}
              onChange={e => setThread('panId', e.currentTarget.value)}
              error={errors['thread.panId']}
              disabled={readOnly}
            />
            <PasswordInput
              label="New network key"
              description={
                mesh.thread?.networkKeySet
                  ? 'This network has its own key. Enter 32 hex digits to replace it, or leave this empty to keep it.'
                  : 'This network uses the published default key. Enter 32 hex digits to give it its own.'
              }
              autoComplete="off"
              value={form.thread.networkKey}
              onChange={e => setThread('networkKey', e.currentTarget.value)}
              error={errors['thread.networkKey']}
              disabled={readOnly || form.thread.useDefaultKey}
            />
            {mesh.thread?.networkKeySet && (
              <Checkbox
                label="Return to the published default key"
                checked={form.thread.useDefaultKey}
                onChange={e =>
                  setThread('useDefaultKey', e.currentTarget.checked)
                }
                disabled={readOnly}
              />
            )}
          </SimpleGrid>
        )}

        {warnings.length > 0 && (
          <Alert
            color="yellow"
            title="Not applied to the nodes"
            icon={<IconAlertTriangle size={16} aria-hidden="true" />}
          >
            <Stack gap={4}>
              {warnings.map(line => (
                <Text size="sm" key={line}>
                  {line}
                </Text>
              ))}
            </Stack>
          </Alert>
        )}
        {shownError && (
          <Alert
            color="red"
            icon={<IconAlertCircle size={16} aria-hidden="true" />}
            withCloseButton
            onClose={() => mutation.reset()}
          >
            Not saved: {problemOf(shownError).detail}
          </Alert>
        )}
        {saved && (
          <Alert
            color="blue"
            icon={<IconInfoCircle size={16} aria-hidden="true" />}
            withCloseButton
            onClose={() => setSaved(null)}
          >
            {saved}
          </Alert>
        )}

        {!readOnly && dirty && (
          <ActionRow note="Writes these settings to the radio and restarts its border router. You are asked first.">
            <Button variant="default" onClick={revert}>
              Cancel
            </Button>
            <Button type="submit" loading={mutation.isPending}>
              Apply network settings…
            </Button>
          </ActionRow>
        )}
      </Stack>
    </form>
  )
}

// ============================================================================
// The mesh's tuning
// ============================================================================

function MeshTuningSettings({
  mesh,
  resetSignal,
  mayTune,
}: {
  readonly mesh: MeshConfig
  readonly resetSignal: number
  /** Whether the signed-in role may change the tuning. */
  readonly mayTune: boolean
}): React.ReactElement {
  const mutation = useUpdateMeshTuning(mesh.radio)
  const [form, setForm] = useState<MeshTuningForm>(mesh.tuning)
  const [errors, setErrors] = useState<FieldErrors>({})
  const [saved, setSaved] = useState(false)

  const revert = useCallback(() => {
    setForm(mesh.tuning)
    setErrors({})
  }, [mesh.tuning])

  useEffect(revert, [revert])

  useEffect(() => {
    if (resetSignal > 0 && mayTune) setForm(DEFAULT_TUNING)
  }, [resetSignal, mayTune])

  const dirty = TUNING_FIELDS.some(
    spec => form[spec.name] !== mesh.tuning[spec.name]
  )

  const onSubmit = (event: React.FormEvent) => {
    event.preventDefault()
    const found = validateMeshTuningForm(form)
    setErrors(found)
    if (Object.keys(found).length > 0) return
    setSaved(false)
    mutation.mutate(
      {
        pollingInterval: Number(form.pollingInterval),
        advertisementInterval: Number(form.advertisementInterval),
        offlineTimeout: Number(form.offlineTimeout),
        rpcTimeout: Number(form.rpcTimeout),
        maxFailedPolls: Number(form.maxFailedPolls),
      },
      {
        onSuccess: () => setSaved(true),
      }
    )
  }

  return (
    <form onSubmit={onSubmit} noValidate>
      <Stack gap="md">
        <div>
          <Text size="sm" fw={600}>
            Mesh tuning
          </Text>
          <Text size="xs" c="dimmed">
            How the gateway polls this mesh&apos;s devices, whatever protocol it
            runs.
          </Text>
        </div>
        {mutation.error && (
          <Alert
            color="red"
            icon={<IconAlertCircle size={16} aria-hidden="true" />}
            withCloseButton
            onClose={() => mutation.reset()}
          >
            Not saved: {problemOf(mutation.error).detail}
          </Alert>
        )}
        {saved && (
          <Alert
            color="blue"
            icon={<IconInfoCircle size={16} aria-hidden="true" />}
            withCloseButton
            onClose={() => setSaved(false)}
          >
            Saved. The mesh polls on the new tuning from its next cycle.
          </Alert>
        )}
        <SimpleGrid
          cols={FIELD_COLUMNS}
          verticalSpacing={0}
          className={styles['pairs']}
        >
          {TUNING_FIELDS.map(spec => (
            <NumberInput
              key={spec.name}
              label={spec.label}
              description={spec.description}
              min={spec.min}
              max={spec.max}
              value={form[spec.name]}
              onChange={v => setForm(f => ({ ...f, [spec.name]: asNumber(v) }))}
              error={errors[spec.name]}
              disabled={!mayTune}
            />
          ))}
        </SimpleGrid>
        {mayTune && dirty && (
          <ActionRow note="Applies at once. Nothing restarts.">
            <Button variant="default" onClick={revert}>
              Cancel
            </Button>
            <Button type="submit" loading={mutation.isPending}>
              Save mesh tuning
            </Button>
          </ActionRow>
        )}
      </Stack>
    </form>
  )
}

// ============================================================================
// TX power
// ============================================================================

/**
 * The radio's TX power: empty shows the default in force as its placeholder,
 * and MAX or MIN shows when the power asked is at a limit.
 */
function TxPowerInput({
  guide,
  value,
  onChange,
  error,
  disabled,
}: {
  readonly guide: TxPowerGuide | null
  readonly value: number | ''
  readonly onChange: (value: number | '') => void
  readonly error: string | undefined
  readonly disabled: boolean
}): React.ReactElement {
  const range = txPowerRange(guide)
  const shown = toTxPowerShown(guide, value)
  return (
    <NumberInput
      label="TX power (dBm)"
      placeholder={shown.placeholder}
      min={range?.min}
      max={range?.max}
      value={value}
      onChange={v => onChange(asNumber(v))}
      error={error}
      disabled={disabled}
      hideControls
      rightSectionWidth={52}
      rightSection={
        shown.tag && (
          <Badge size="xs" variant="light" color="gray">
            {shown.tag}
          </Badge>
        )
      }
    />
  )
}

// ============================================================================
// The radio's status, and recovering it
// ============================================================================

/**
 * How the radio's border router is doing, from the gateway's status, and the
 * recovery the gateway offers for it: restarting the border router and its
 * RCP with the settings already saved.
 *
 * Applying network settings restarts the same service; this is the restart
 * that changes nothing, for a mesh that has stopped answering. An RCP fault
 * needs no button: wsbrd exits on it and Docker restarts it
 * (`rcp_health_monitor.py`), which the fault count records.
 */
function RadioStatus({
  radio,
  protocolLabel,
}: {
  readonly radio: MeshConfig['radio']
  readonly protocolLabel: string
}): React.ReactElement {
  const { data: status } = useGatewayStatus()
  const restart = useRestartRadio(radio)
  const mayRestart = useRoleMayDo(RESET_RCP)
  const mesh = status?.meshes?.find(m => m.radio === radio)
  const isWisun = protocolLabel === 'Wi-SUN'

  const confirmRestart = () =>
    modals.openConfirmModal({
      title: `Recover the ${protocolLabel} radio?`,
      children: (
        <Stack gap="xs">
          <Text size="sm">
            The border router and its RCP restart with the settings already
            saved. Nothing is changed.
          </Text>
          <Text size="sm">
            {isWisun
              ? 'Every Wi-SUN node re-authenticates and rejoins, which takes several minutes. Devices show offline until they do.'
              : 'The Thread network resumes, and its nodes reattach within a minute or so.'}
          </Text>
        </Stack>
      ),
      labels: { confirm: 'Restart', cancel: 'Cancel' },
      confirmProps: { color: 'red' },
      centered: true,
      onConfirm: () => restart.mutate(),
    })

  return (
    <Stack gap="sm">
      <Text size="sm" fw={600}>
        RCP (Radio CoProcessor)
      </Text>
      <SimpleGrid cols={{ base: 2, sm: 4 }}>
        <StatusFact
          label="Border router"
          value={mesh ? MESH_LINK_LABEL[meshLinkStatus(mesh.state)] : '…'}
        />
        <StatusFact
          label="Nodes online"
          value={
            mesh
              ? `${mesh.onlineNodeCount} of ${mesh.registeredNodeCount}`
              : '…'
          }
        />
        <StatusFact
          label="Poll success"
          value={
            mesh?.pollSuccessRatePct == null
              ? '—'
              : `${Math.round(mesh.pollSuccessRatePct)}%`
          }
        />
        {mesh?.rcpHealth && (
          <StatusFact
            label="RCP faults (24 h)"
            value={String(mesh.rcpHealth.fatalCount24H)}
          />
        )}
      </SimpleGrid>
      {restart.error && (
        <Alert
          color="red"
          icon={<IconAlertCircle size={16} aria-hidden="true" />}
          withCloseButton
          onClose={() => restart.reset()}
        >
          The radio was not recovered: {problemOf(restart.error).detail}
        </Alert>
      )}
      {restart.isSuccess && (
        <Alert
          color="blue"
          icon={<IconInfoCircle size={16} aria-hidden="true" />}
          withCloseButton
          onClose={() => restart.reset()}
        >
          The border router and its RCP restarted.
        </Alert>
      )}
      {mayRestart && (
        <ActionRow
          single
          note={`Restarts the border router and its RCP with the saved settings, changing nothing. For a mesh whose nodes have stopped answering (Nodes online at 0, or Poll success falling) while the border router shows Up.${isWisun ? ' An RCP fault restarts it by itself.' : ''} You are asked first.`}
        >
          <Button
            variant="outline"
            color="red"
            loading={restart.isPending}
            onClick={confirmRestart}
          >
            Recover radio…
          </Button>
        </ActionRow>
      )}
    </Stack>
  )
}

// ============================================================================
// The join string
// ============================================================================

/**
 * A Thread mesh's join string, for the owner preparing its nodes: shown only
 * after a confirmation that says what it is, with a copy button and the
 * console commands, and let go on Hide. Masked in session replay.
 */
function JoinString({
  radio,
}: {
  readonly radio: MeshConfig['radio']
}): React.ReactElement {
  const join = useJoinString(radio)

  const confirmShow = () =>
    modals.openConfirmModal({
      title: 'Show the join string?',
      children: (
        <Text size="sm">
          This string lets a device join your network; treat it like a password.
          Do not save it in a file, a ticket or a chat.
        </Text>
      ),
      labels: { confirm: 'Show', cancel: 'Cancel' },
      centered: true,
      onConfirm: () => join.mutate(),
    })

  const mask = { [TELEMETRY_MASK_ATTR]: true }

  return (
    <Stack gap="sm">
      <Text size="sm" fw={600}>
        Join string
      </Text>
      {join.error && (
        <Alert
          color="red"
          icon={<IconAlertCircle size={16} aria-hidden="true" />}
          withCloseButton
          onClose={() => join.reset()}
        >
          The join string was not read: {problemOf(join.error).detail}
        </Alert>
      )}
      {join.data && (
        <Stack gap="xs" {...mask}>
          <Group gap="xs" wrap="nowrap" align="flex-start">
            <Code
              block
              style={{
                flex: 1,
                wordBreak: 'break-all',
                whiteSpace: 'pre-wrap',
              }}
              aria-label="Join string"
            >
              {join.data.joinString}
            </Code>
            <CopyButton value={join.data.joinString}>
              {({ copied, copy }) => (
                <Button
                  variant="light"
                  size="xs"
                  onClick={copy}
                  leftSection={
                    copied ? (
                      <IconCheck size={14} aria-hidden="true" />
                    ) : (
                      <IconCopy size={14} aria-hidden="true" />
                    )
                  }
                >
                  {copied ? 'Copied' : 'Copy'}
                </Button>
              )}
            </CopyButton>
          </Group>
          <Text size="xs" c="dimmed">
            On each device&apos;s console, type:
          </Text>
          <Code block aria-label="Console commands">
            {join.data.commands.join('\n')}
          </Code>
        </Stack>
      )}
      <ActionRow note="The string a device joins this Thread network with. It holds the network key. You are asked first.">
        {join.data ? (
          <Button variant="outline" onClick={() => join.reset()}>
            Hide
          </Button>
        ) : (
          <Button
            variant="outline"
            loading={join.isPending}
            onClick={confirmShow}
          >
            Show join string…
          </Button>
        )}
      </ActionRow>
    </Stack>
  )
}

function StatusFact({
  label,
  value,
}: {
  readonly label: string
  readonly value: string
}): React.ReactElement {
  return (
    <div>
      <Text size="xs" c="dimmed">
        {label}
      </Text>
      <Text size="sm">{value}</Text>
    </div>
  )
}

// ============================================================================
// Mesh statistics
// ============================================================================

/** Zero the gateway's poll counters, on every mesh at once. */
function MeshStatisticsCard(): React.ReactElement {
  const reset = useResetMeshStatistics()
  const mayReset = useRoleMayDo(RESET_MESH_STATS)
  const { primaryColor } = useMantineTheme()

  const confirmReset = () =>
    modals.openConfirmModal({
      title: 'Reset the mesh statistics?',
      children: (
        <Text size="sm">
          Every device&apos;s poll count, answer count and missed polls start
          again from zero, on every mesh. The radios and the devices are not
          touched.
        </Text>
      ),
      labels: { confirm: 'Reset the statistics', cancel: 'Cancel' },
      centered: true,
      onConfirm: () => reset.mutate(),
    })

  return (
    <BaseCard component="section" aria-labelledby="mesh-statistics">
      <Stack gap="sm">
        <Group gap="xs" wrap="nowrap" align="center">
          <IconChartBar
            size={22}
            color={`var(--mantine-color-${primaryColor}-filled)`}
            aria-hidden="true"
          />
          <Title order={3} id="mesh-statistics">
            Mesh Statistics
          </Title>
        </Group>
        <Text size="sm" c="dimmed">
          The gateway counts each device&apos;s polls, answers and missed polls,
          which the device pages show as its poll success. Reset them to measure
          from now, after a change to the mesh.
        </Text>
        {reset.error && (
          <Alert
            color="red"
            icon={<IconAlertCircle size={16} aria-hidden="true" />}
            withCloseButton
            onClose={() => reset.reset()}
          >
            Not reset: {problemOf(reset.error).detail}
          </Alert>
        )}
        {reset.data && (
          <Alert
            color="blue"
            icon={<IconInfoCircle size={16} aria-hidden="true" />}
            withCloseButton
            onClose={() => reset.reset()}
          >
            Reset for {reset.data.resetCount} of {reset.data.totalNodes}{' '}
            devices.
          </Alert>
        )}
        {mayReset && (
          <Group justify="flex-end">
            <Button
              variant="outline"
              loading={reset.isPending}
              onClick={confirmReset}
            >
              Reset mesh statistics
            </Button>
          </Group>
        )}
      </Stack>
    </BaseCard>
  )
}
