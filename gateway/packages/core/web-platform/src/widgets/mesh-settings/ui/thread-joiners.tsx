// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * ThreadJoiners: a Thread mesh's nodes joining by joining code, and Add node.
 *
 * The gateway is its Thread network's commissioner. Add node asks for a new
 * node's factory EUI-64 and its joining code (masked as it is typed), and an
 * optional window; the code is sent once and never shown again, and the form
 * forgets it when it closes. The list says, for each node added since the
 * gateway started, whether it is waiting, has joined (registered with the
 * gateway) or expired, and is read again every few seconds while one waits.
 * A viewer sees the list; adding and removing are an operator's.
 */

import {
  Alert,
  Badge,
  Button,
  Group,
  Modal,
  NumberInput,
  PasswordInput,
  Stack,
  Text,
  TextInput,
  useMatches,
} from '@mantine/core'
import { IconAlertCircle, IconTrash } from '@tabler/icons-react'
import { useState } from 'react'

import { TELEMETRY_MASK_ATTR } from '@iot/ui/shared/lib/telemetry-mask'
import { problemOf } from '../../../entities/mesh'
import { useRoleMayDo, type RoleOperation } from '../../../shared/lib/roles'
import type { MeshConfig } from '../../../shared/api/generated/types.gen'
import {
  useAddThreadJoiner,
  useRemoveThreadJoiner,
  useThreadJoiners,
} from '../api/thread-joiners.queries'
import {
  EMPTY_JOINER_FORM,
  JOINER_MINUTES_MAX,
  JOINER_MINUTES_MIN,
  commissionerNotice,
  toJoinerAdd,
  toJoinerRow,
  validateJoinerForm,
  type JoinerForm,
} from '../model/thread-joiners.presenters'
import type { FieldErrors } from '../model/mesh-settings.presenters'
import { ActionRow } from './action-row'

const READ_JOINERS: RoleOperation = 'GET /api/v1/gateway/meshes/{radio}/joiners'
const ADD_JOINER: RoleOperation = 'POST /api/v1/gateway/meshes/{radio}/joiners'
const REMOVE_JOINER: RoleOperation =
  'DELETE /api/v1/gateway/meshes/{radio}/joiners/{eui64}'

export function ThreadJoiners({
  radio,
}: {
  readonly radio: MeshConfig['radio']
}): React.ReactElement | null {
  const mayRead = useRoleMayDo(READ_JOINERS)
  const mayAdd = useRoleMayDo(ADD_JOINER)
  const mayRemove = useRoleMayDo(REMOVE_JOINER)
  const list = useThreadJoiners(radio, mayRead)
  const remove = useRemoveThreadJoiner(radio)
  const [adding, setAdding] = useState(false)

  if (!mayRead) return null

  const notice = list.data ? commissionerNotice(list.data) : null
  const now = Date.now()

  return (
    <Stack gap="sm">
      <Text size="sm" fw={600}>
        Joining nodes
      </Text>
      {list.error && (
        <Alert
          color="red"
          icon={<IconAlertCircle size={16} aria-hidden="true" />}
        >
          The joining nodes were not read: {problemOf(list.error).detail}
        </Alert>
      )}
      {notice && (
        <Alert
          color="yellow"
          icon={<IconAlertCircle size={16} aria-hidden="true" />}
        >
          {notice}
        </Alert>
      )}
      {remove.error && (
        <Alert
          color="red"
          icon={<IconAlertCircle size={16} aria-hidden="true" />}
          withCloseButton
          onClose={() => remove.reset()}
        >
          The node was not removed: {problemOf(remove.error).detail}
        </Alert>
      )}
      {list.data && list.data.joiners.length > 0 && (
        <Stack gap="xs" component="ul" aria-label="Joining nodes" p={0} m={0}>
          {list.data.joiners.map(joiner => {
            const row = toJoinerRow(joiner, now)
            return (
              <Group
                key={row.eui64}
                component="li"
                gap="sm"
                wrap="nowrap"
                justify="space-between"
                style={{ listStyle: 'none' }}
              >
                <Stack gap={0}>
                  <Group gap="xs">
                    <Text size="sm" ff="monospace">
                      {row.label}
                    </Text>
                    <Badge variant="light" color={row.color}>
                      {row.stateLabel}
                    </Badge>
                  </Group>
                  <Text size="xs" c="dimmed">
                    {row.detail}
                  </Text>
                </Stack>
                {mayRemove && (
                  <Button
                    variant="subtle"
                    color="red"
                    size="xs"
                    leftSection={<IconTrash size={14} aria-hidden="true" />}
                    aria-label={`Remove ${row.label}`}
                    loading={remove.isPending && remove.variables === row.eui64}
                    onClick={() => remove.mutate(row.eui64)}
                  >
                    Remove
                  </Button>
                )}
              </Group>
            )
          })}
        </Stack>
      )}
      {mayAdd && (
        <ActionRow
          single
          note="Admits a new node that proves it holds its joining code. The network key stays on the mesh."
        >
          <Button variant="outline" onClick={() => setAdding(true)}>
            Add node…
          </Button>
        </ActionRow>
      )}
      {adding && (
        <AddNodeDialog radio={radio} onClose={() => setAdding(false)} />
      )}
    </Stack>
  )
}

/**
 * The Add node form. Mounted only while open, so closing it drops the joining
 * code typed into it; a node it adds closes it, and the code is not shown again.
 */
function AddNodeDialog({
  radio,
  onClose,
}: {
  readonly radio: MeshConfig['radio']
  readonly onClose: () => void
}): React.ReactElement {
  const add = useAddThreadJoiner(radio)
  const [form, setForm] = useState<JoinerForm>(EMPTY_JOINER_FORM)
  const [errors, setErrors] = useState<FieldErrors>({})
  const phone = useMatches({ base: true, sm: false })
  const mask = { [TELEMETRY_MASK_ATTR]: true }

  const submit = (event: React.FormEvent) => {
    event.preventDefault()
    const found = validateJoinerForm(form)
    setErrors(found)
    if (Object.keys(found).length > 0) return
    add.mutate(toJoinerAdd(form), {
      onSuccess: () => {
        add.reset()
        onClose()
      },
    })
  }

  const close = () => {
    if (!add.isPending) onClose()
  }

  const cancel = (
    <Button
      variant="subtle"
      onClick={close}
      disabled={add.isPending}
      fullWidth={phone}
    >
      Cancel
    </Button>
  )
  const confirm = (
    <Button type="submit" loading={add.isPending} fullWidth={phone}>
      Add node
    </Button>
  )

  return (
    <Modal
      opened
      onClose={close}
      title="Add a Thread node"
      centered
      closeButtonProps={{ 'aria-label': 'Close' }}
    >
      <form onSubmit={submit} noValidate>
        <Stack gap="md">
          <Text size="sm">
            The node joins with this joining code within the window. Its EUI-64
            and joining code are on its label or its console.
          </Text>
          <TextInput
            label="EUI-64"
            description="The node's Thread factory EUI-64: 16 hex digits"
            value={form.eui64}
            onChange={e => {
              const eui64 = e.currentTarget.value
              setForm(f => ({ ...f, eui64 }))
            }}
            error={errors['eui64']}
            autoComplete="off"
            spellCheck={false}
            required
          />
          <PasswordInput
            label="Joining code"
            description="6 to 32 letters and digits (no I, O, Q or Z)"
            value={form.code}
            onChange={e => {
              const code = e.currentTarget.value
              setForm(f => ({ ...f, code }))
            }}
            error={errors['code']}
            autoComplete="off"
            required
            {...mask}
          />
          <NumberInput
            label="Window"
            description="How long the node may join for"
            suffix=" min"
            min={JOINER_MINUTES_MIN}
            max={JOINER_MINUTES_MAX}
            allowDecimal={false}
            value={form.minutes}
            onChange={v =>
              setForm(f => ({
                ...f,
                minutes: typeof v === 'number' ? v : v === '' ? '' : Number(v),
              }))
            }
            error={errors['minutes']}
          />
          {add.error && (
            <Text size="sm" c="red" role="alert">
              The node was not added: {problemOf(add.error).detail}
            </Text>
          )}
          {phone ? (
            <Stack gap="sm">
              {confirm}
              {cancel}
            </Stack>
          ) : (
            <Group justify="flex-end" gap="md">
              {cancel}
              {confirm}
            </Group>
          )}
        </Stack>
      </form>
    </Modal>
  )
}
