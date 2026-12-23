// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

import type { ReactElement } from 'react'
import { Alert, Group, SimpleGrid, Stack, Table, Text } from '@mantine/core'
import {
  IconAlertTriangle,
  IconBell,
  IconBluetooth,
  IconChartLine,
  IconNetwork,
  IconTemperature,
} from '@tabler/icons-react'
import { SkeletonRegion } from '@iot/ui/skeletons'

import {
  DetailSection,
  LabeledRows,
  TONE_COLOR,
  ToneBadge,
} from '@iot/web-platform/console'
import type {
  BleSensorRowVm,
  EnvSensorDetailViewModel,
  EnvSensorTrendViewModel,
  ReadingVm,
  UplinkVm,
} from './env-sensor.vm'
import { TrendChart, TrendChartSkeleton } from './TrendChart'

function Reading({
  label,
  reading,
}: {
  readonly label: string
  readonly reading: ReadingVm
}): ReactElement {
  const color = TONE_COLOR[reading.tone]
  return (
    <Stack gap={4}>
      <Text
        size="xs"
        c="dimmed"
        tt="uppercase"
        style={{ letterSpacing: '0.05em' }}
      >
        {label}
      </Text>
      <Group gap={6} align="baseline" wrap="nowrap">
        <Text
          fz={36}
          fw={600}
          style={{ fontVariantNumeric: 'tabular-nums', lineHeight: 1 }}
          {...(color ? { c: color } : {})}
        >
          {reading.value}
        </Text>
        <Text size="lg" c="dimmed">
          {reading.unit}
        </Text>
      </Group>
      <Text size="xs" c="dimmed">
        {reading.band}
      </Text>
    </Stack>
  )
}

/** Live temperature and humidity, or the fault state when the board is silent. */
export function EnvSensorReadingsCard({
  vm,
}: {
  readonly vm: EnvSensorDetailViewModel
}): ReactElement {
  return (
    <DetailSection
      title="Readings"
      icon={IconTemperature}
      actions={<ToneBadge tone={vm.sensor.tone} label={vm.sensor.label} />}
    >
      <Stack gap="md">
        {vm.isSensorFault && (
          <Alert
            color="red"
            variant="light"
            icon={<IconAlertTriangle size={18} />}
            title="The sensor board is not responding"
          >
            Readings are withheld until the board answers again.
          </Alert>
        )}
        <SimpleGrid cols={2} spacing="md">
          <Reading label="Temperature" reading={vm.temperature} />
          <Reading label="Humidity" reading={vm.humidity} />
        </SimpleGrid>
      </Stack>
    </DetailSection>
  )
}

/** Each alarm condition the sensor evaluates, with its current state. */
export function EnvSensorConditionsCard({
  vm,
}: {
  readonly vm: EnvSensorDetailViewModel
}): ReactElement {
  return (
    <DetailSection
      title="Alarm Conditions"
      subtitle={vm.conditionsSummary}
      icon={IconBell}
    >
      {vm.conditions.length === 0 ? (
        <Text size="sm" c="dimmed">
          This sensor has not reported its alarm conditions yet.
        </Text>
      ) : (
        <Stack gap="xs">
          {vm.conditions.map(condition => (
            <Group
              key={condition.id}
              justify="space-between"
              gap="xs"
              wrap="nowrap"
            >
              <Text size="sm">{condition.label}</Text>
              {/* The label wraps; the state badge keeps its full width. */}
              <div style={{ flexShrink: 0 }}>
                <ToneBadge tone={condition.tone} label={condition.stateLabel} />
              </div>
            </Group>
          ))}
        </Stack>
      )}
    </DetailSection>
  )
}

/**
 * Where the node sits in the Thread mesh, from its own report. Only a Thread
 * node reports one, so the overview shows this card only when there is one.
 */
export function ThreadUplinkCard({
  uplink,
}: {
  readonly uplink: UplinkVm
}): ReactElement {
  return (
    <DetailSection
      title="Thread Uplink"
      icon={IconNetwork}
      actions={<ToneBadge tone={uplink.role.tone} label={uplink.role.label} />}
    >
      <LabeledRows rows={uplink.rows} />
    </DetailSection>
  )
}

const BLE_COLUMNS = [
  'Address',
  'Temperature',
  'Humidity',
  'Battery',
  'Signal',
  'Heard',
] as const

/**
 * The BLE sensors the node hears nearby (BTHome), with each one's latest
 * readings, battery and signal. The node reports the strongest six in range.
 */
export function BleSensorsCard({
  sensors,
}: {
  readonly sensors: readonly BleSensorRowVm[]
}): ReactElement {
  return (
    <DetailSection
      title="BLE Sensors"
      subtitle={
        sensors.length === 1 ? '1 in range' : `${sensors.length} in range`
      }
      icon={IconBluetooth}
    >
      {sensors.length === 0 ? (
        <Text size="sm" c="dimmed">
          The node hears no BLE sensors.
        </Text>
      ) : (
        <Table.ScrollContainer minWidth={560}>
          <Table striped verticalSpacing={4} fz="sm">
            <Table.Thead>
              <Table.Tr>
                {BLE_COLUMNS.map(c => (
                  <Table.Th key={c} ta={c === 'Address' ? 'left' : 'right'}>
                    {c}
                  </Table.Th>
                ))}
              </Table.Tr>
            </Table.Thead>
            <Table.Tbody>
              {sensors.map(row => (
                <Table.Tr key={row.address}>
                  <Table.Td ff="monospace">{row.address}</Table.Td>
                  {[
                    row.temperature,
                    row.humidity,
                    row.battery,
                    row.signal,
                    row.heard,
                  ].map((value, i) => (
                    <Table.Td
                      key={BLE_COLUMNS[i + 1]}
                      ta="right"
                      style={{ fontVariantNumeric: 'tabular-nums' }}
                      {...(i === 2 && TONE_COLOR[row.batteryTone]
                        ? { c: TONE_COLOR[row.batteryTone] }
                        : {})}
                    >
                      {value}
                    </Table.Td>
                  ))}
                </Table.Tr>
              ))}
            </Table.Tbody>
          </Table>
        </Table.ScrollContainer>
      )}
    </DetailSection>
  )
}

/** Temperature and humidity over time, each against its alarm thresholds. */
export function EnvSensorTrendCard({
  vm,
  loading,
  failed,
}: {
  readonly vm: EnvSensorTrendViewModel | null
  readonly loading?: boolean
  readonly failed?: boolean
}): ReactElement {
  if (loading) {
    // The loaded card's shape: a subtitle line (blank until the caption is
    // known), both charts and the key, so the cards below never move.
    return (
      <DetailSection title="Trend" icon={IconChartLine} subtitle={' '}>
        <SkeletonRegion>
          <Stack gap="md">
            <TrendChartSkeleton label="Temperature" />
            <TrendChartSkeleton label="Humidity" />
            <TrendKey />
          </Stack>
        </SkeletonRegion>
      </DetailSection>
    )
  }
  const trend =
    vm && (vm.trend.temperature.hasSeries || vm.trend.humidity.hasSeries)
      ? vm.trend
      : null
  return (
    <DetailSection
      title="Trend"
      icon={IconChartLine}
      {...(vm?.caption ? { subtitle: vm.caption } : {})}
    >
      {failed ? (
        <Text size="sm" c="dimmed">
          Trend unavailable — the gateway API could not be reached.
        </Text>
      ) : trend === null ? (
        <Stack gap={4} py="xs">
          <Text size="sm" fw={500}>
            No trend history yet
          </Text>
          <Text size="sm" c="dimmed">
            The chart fills in as the sensor reports.
          </Text>
        </Stack>
      ) : (
        <Stack gap="md">
          <TrendChart
            label="Temperature"
            metric={trend.temperature}
            newestAt={vm?.newestAt ?? null}
            color="orange"
          />
          <TrendChart
            label="Humidity"
            metric={trend.humidity}
            newestAt={vm?.newestAt ?? null}
            color="blue"
          />
          <TrendKey />
        </Stack>
      )}
    </DetailSection>
  )
}

function TrendKey(): ReactElement {
  return (
    <Text size="xs" c="dimmed">
      Dashed line: an alarm threshold, drawn when it falls inside the
      chart’s scale.
    </Text>
  )
}
