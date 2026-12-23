// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * The environmental sensor's overview inside the console's device page, the
 * app mounted at the device's route against a stubbed gateway API (jsdom):
 * the device union this app's registry composes validates the sensor, and
 * the page renders the kind's own view through the registry.
 */
import { afterEach, describe, expect, it, vi } from 'vitest'
import { render, screen, within } from '@testing-library/react'
import { QueryClient } from '@tanstack/react-query'
import { createMemoryRouter, RouterProvider } from 'react-router-dom'
import { Timestamp } from '@iot/ui/shared/lib/timestamp'
import { envelope, stubApi } from '@iot/web-platform/console/test-utils'
import type { EnvironmentTrendsResponse } from '@iot/web-platform/shared/api/generated/types.gen'

import { AppProviders } from '@/app/app'
import { appRoutes } from '@/app/router'
import { envSensorDevice, envSensorState } from './env-fixtures'

const SIGNED_IN = {
  '/v1/auth/me': {
    status: 200,
    body: envelope({
      username: 'admin',
      displayName: 'Admin',
      isAdmin: true,
      role: 'owner',
      can: [],
    }),
  },
}

function renderAt(id: string): void {
  const router = createMemoryRouter(appRoutes, {
    initialEntries: [`/devices/${id}`],
  })
  render(
    <AppProviders
      client={
        new QueryClient({ defaultOptions: { queries: { retry: false } } })
      }
    >
      <RouterProvider router={router} />
    </AppProviders>
  )
}

afterEach(() => vi.unstubAllGlobals())

// The sensor view is loaded lazily, after the header; on a loaded machine
// loading it takes longer than findBy's default second.
const LAZY_VIEW = { timeout: 5000 }
// A test that waits on the lazy view needs room beyond that wait for the
// render after it; the default 5 s would spend it all on the wait.
const LAZY_TEST = { timeout: 15_000 }

const TRENDS: EnvironmentTrendsResponse = {
  periodHours: 24,
  temperature: [20, 21],
  humidity: [45, 46],
  samples: [
    { at: new Timestamp('2026-09-22T12:00:00Z'), airTemp: 21.5, humidity: 43 },
    { at: new Timestamp('2026-09-22T12:05:00Z'), airTemp: 22, humidity: 44 },
    { at: new Timestamp('2026-09-22T12:10:00Z'), airTemp: 22.5, humidity: 44 },
  ],
}


describe('device page — environmental sensor', LAZY_TEST, () => {
  it('shows the live readings, conditions, uplink and trend', async () => {
    stubApi({
      ...SIGNED_IN,
      '/v1/devices/node-1/view-model': {
        status: 200,
        body: envelope(envSensorDevice()),
      },
      '/v1/devices/node-1/environment-trends?hours=24': {
        status: 200,
        body: envelope(TRENDS),
      },
    })
    renderAt('node-1')

    expect(
      await screen.findByRole('heading', { name: 'Server Room', level: 2 })
    ).toBeInTheDocument()
    expect(screen.getByText('Environmental Sensor')).toBeInTheDocument()

    // Readings (the lazy sensor view resolves after the header).
    const readings = await screen.findByRole(
      'region',
      { name: 'Readings' },
      LAZY_VIEW
    )
    expect(within(readings).getByText('22.5')).toBeInTheDocument()
    expect(within(readings).getByText('°C')).toBeInTheDocument()
    expect(within(readings).getByText('44')).toBeInTheDocument()
    expect(within(readings).getByText('%RH')).toBeInTheDocument()
    expect(within(readings).getByText('Sensor OK')).toBeInTheDocument()

    // The thresholds are settings: they are on the Settings tab, not here.
    expect(
      screen.queryByRole('region', { name: 'Alarm Thresholds' })
    ).not.toBeInTheDocument()

    const conditions = screen.getByRole('region', { name: 'Alarm Conditions' })
    expect(within(conditions).getByText('High temperature')).toBeInTheDocument()
    expect(within(conditions).getAllByText('Normal')).toHaveLength(5)

    const uplink = screen.getByRole('region', { name: 'Thread Uplink' })
    expect(within(uplink).getByText('0x4c01')).toBeInTheDocument()
    expect(within(uplink).getByText('-67 dBm')).toBeInTheDocument()
    expect(within(uplink).getByText('33 dB')).toBeInTheDocument()

    const ble = screen.getByRole('region', { name: 'BLE Sensors' })
    expect(within(ble).getByText('2 in range')).toBeInTheDocument()
    expect(within(ble).getByText('c2:4e:5a:00:01:11')).toBeInTheDocument()
    expect(within(ble).getByText('23.1 °C')).toBeInTheDocument()
    expect(within(ble).getByText('90 % · 2.95 V')).toBeInTheDocument()
    expect(within(ble).getByText('48 %RH')).toBeInTheDocument()

    expect(
      await screen.findByRole('img', { name: /temperature trend/i }, LAZY_VIEW)
    ).toBeInTheDocument()
    expect(
      screen.getByRole('img', { name: /humidity trend/i })
    ).toBeInTheDocument()
    expect(screen.getByText('Last 10 min · 3 readings')).toBeInTheDocument()
    expect(
      screen.getByText(/Dashed line: an alarm threshold/).textContent
    ).toMatch(/the chart\u2019s scale\.$/)
  })

  it('shows a sensor fault instead of readings, and an empty uplink state', async () => {
    stubApi({
      ...SIGNED_IN,
      '/v1/devices/node-1/view-model': {
        status: 200,
        body: envelope(
          envSensorDevice({
            envSensor: envSensorState({ sensorOk: false, uplink: null }),
          })
        ),
      },
      '/v1/devices/node-1/environment-trends?hours=24': {
        status: 200,
        body: envelope({
          ...TRENDS,
          samples: [],
          temperature: [],
          humidity: [],
        }),
      },
    })
    renderAt('node-1')

    const readings = await screen.findByRole(
      'region',
      { name: 'Readings' },
      LAZY_VIEW
    )
    expect(within(readings).getByText('Sensor fault')).toBeInTheDocument()
    expect(within(readings).queryByText('22.5')).not.toBeInTheDocument()
    // A node that reports no thrdnet (a Wi-SUN node) has no uplink card.
    expect(
      screen.queryByRole('region', { name: 'Thread Uplink' })
    ).not.toBeInTheDocument()
    expect(
      await screen.findByText('No trend history yet', {}, LAZY_VIEW)
    ).toBeInTheDocument()
  })
})
