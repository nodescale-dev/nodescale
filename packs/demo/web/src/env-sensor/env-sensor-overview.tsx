// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

import type { ReactElement } from 'react'
import { SimpleGrid, Stack } from '@mantine/core'
import { useParams } from 'react-router-dom'
import { useUnitsStore } from '@iot/web-platform/app/stores'

import {
  DeviceSummaryCard,
  toDeviceSummaryViewModel,
  useDeviceViewModel,
} from '@iot/web-platform/console'

import { demoDeviceKindLabel, type DemoDeviceViewModel } from '@/app/device-registry'
import {
  BleSensorsCard,
  EnvSensorConditionsCard,
  EnvSensorReadingsCard,
  EnvSensorTrendCard,
  ThreadUplinkCard,
} from './EnvSensorCards'
import { useEnvironmentTrends } from './env-sensor.queries'
import {
  toEnvSensorDetailViewModel,
  toEnvSensorTrendViewModel,
} from './env-sensor.vm'

/**
 * The environmental sensor's device-page body: the kind's overview view in the
 * demo registry. Propless, as the registry contract asks: it reads the device id
 * from the route and the device from the page's own (shared, cached) query.
 *
 * Layout, most urgent first: live readings beside the alarm conditions; the
 * trend chart across the full width; the BLE sensors the node hears, across
 * the full width too; then the Thread uplink (a Thread node's only) and the
 * device summary. The alarm thresholds are settings, so they
 * are on the Settings tab, not here. Every grid collapses to one column below
 * a desktop width, where two cards side by side would squeeze their label and
 * value rows.
 */
export default function EnvSensorOverview(): ReactElement | null {
  const { id = '' } = useParams()
  // The device page's device, validated against this app's union: a sensor
  // arrives as the sensor's variant, which the page reads as the generic one.
  const device = useDeviceViewModel(id).data as DemoDeviceViewModel | undefined
  const isSensor = device?.kind === 'env_sensor'
  const trendsQuery = useEnvironmentTrends(id, isSensor)
  const temperatureUnit = useUnitsStore(s => s.temperatureUnit)

  if (device?.kind !== 'env_sensor') return null

  const vm = toEnvSensorDetailViewModel(device.envSensor, temperatureUnit)
  const summary = toDeviceSummaryViewModel(
    device,
    demoDeviceKindLabel(device.kind)
  )
  const trend = trendsQuery.data
    ? toEnvSensorTrendViewModel(
        trendsQuery.data,
        device.envSensor,
        temperatureUnit
      )
    : null

  return (
    <Stack gap="lg">
      <SimpleGrid cols={{ base: 1, md: 2 }} spacing="lg">
        <EnvSensorReadingsCard vm={vm} />
        <EnvSensorConditionsCard vm={vm} />
      </SimpleGrid>
      <EnvSensorTrendCard
        vm={trend}
        loading={trendsQuery.isPending && trendsQuery.fetchStatus !== 'idle'}
        failed={trendsQuery.isError && !trendsQuery.data}
      />
      <BleSensorsCard sensors={vm.bleSensors} />
      <SimpleGrid cols={{ base: 1, md: 2 }} spacing="lg">
        {vm.uplink && <ThreadUplinkCard uplink={vm.uplink} />}
        <DeviceSummaryCard vm={summary} />
      </SimpleGrid>
    </Stack>
  )
}
