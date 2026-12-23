// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

import { describe, expect, it } from 'vitest'
import { Timestamp } from '@iot/ui/shared/lib/timestamp'

import type { EnvironmentTrendsResponse } from '@iot/web-platform/shared/api/generated/types.gen'
import { bleSensor, envSensorState, threadUplink } from './env-fixtures'
import {
  toBleSensorRows,
  toEnvSensorDetailViewModel,
  toEnvSensorTrendViewModel,
} from './env-sensor.vm'

describe('toEnvSensorDetailViewModel — readings', () => {
  it('formats live temperature and humidity with units', () => {
    const vm = toEnvSensorDetailViewModel(envSensorState())
    expect(vm.sensor).toEqual({ tone: 'normal', label: 'Sensor OK' })
    expect(vm.temperature).toEqual({
      value: '22.5',
      unit: '°C',
      tone: 'neutral',
      band: 'Alarms below 5.0\u00a0°C or above 30.0\u00a0°C',
    })
    expect(vm.humidity).toEqual({
      value: '44',
      unit: '%RH',
      tone: 'neutral',
      band: 'Alarms below 20\u00a0%RH or above 80\u00a0%RH',
    })
  })

  it('shows temperatures in °F on an Imperial site', () => {
    const vm = toEnvSensorDetailViewModel(envSensorState(), 'F')
    expect(vm.temperature).toEqual({
      value: '72.5',
      unit: '°F',
      tone: 'neutral',
      band: 'Alarms below 41.0\u00a0°F or above 86.0\u00a0°F',
    })
    // Humidity has no imperial form.
    expect(vm.humidity.unit).toBe('%RH')
  })

  it('describes a one-sided or missing alarm band', () => {
    const vm = toEnvSensorDetailViewModel(
      envSensorState({ tempLow: null, humHigh: null, humLow: null })
    )
    expect(vm.temperature.band).toBe('Alarms above 30.0\u00a0°C')
    expect(vm.humidity.band).toBe('No alarm thresholds set')
  })

  it('em-dashes a reading the sensor has not produced', () => {
    const vm = toEnvSensorDetailViewModel(
      envSensorState({ airTemp: null, humidity: null })
    )
    expect(vm.temperature.value).toBe('—')
    expect(vm.humidity.value).toBe('—')
  })

  it('puts the sensor into a fault state and withholds readings when the board is not responding', () => {
    const vm = toEnvSensorDetailViewModel(envSensorState({ sensorOk: false }))
    expect(vm.sensor).toEqual({ tone: 'critical', label: 'Sensor fault' })
    expect(vm.isSensorFault).toBe(true)
    expect(vm.temperature.value).toBe('—')
    expect(vm.humidity.value).toBe('—')
  })

  it('says so when the sensor state is not yet known', () => {
    const vm = toEnvSensorDetailViewModel(envSensorState({ sensorOk: null }))
    expect(vm.sensor).toEqual({
      tone: 'neutral',
      label: 'Sensor state unknown',
    })
    expect(vm.isSensorFault).toBe(false)
  })

  it('tints a reading whose alarm condition is active', () => {
    const state = envSensorState()
    const vm = toEnvSensorDetailViewModel({
      ...state,
      conditions: state.conditions.map(c =>
        c.id === 'hum_high' ? { ...c, active: true } : c
      ),
    })
    expect(vm.humidity.tone).toBe('critical')
    expect(vm.temperature.tone).toBe('neutral')
  })
})

describe('toEnvSensorDetailViewModel — conditions', () => {
  it('classifies each condition as active, returned to normal, or normal', () => {
    const state = envSensorState()
    const vm = toEnvSensorDetailViewModel({
      ...state,
      conditions: state.conditions.map(c =>
        c.id === 'temp_high'
          ? { ...c, active: true }
          : c.id === 'hum_low'
            ? { ...c, returnedToNormal: true }
            : c
      ),
    })
    const byId = Object.fromEntries(vm.conditions.map(c => [c.id, c]))
    expect(byId['temp_high']).toMatchObject({
      label: 'High temperature',
      stateLabel: 'Active',
      tone: 'critical',
    })
    expect(byId['hum_low']).toMatchObject({
      stateLabel: 'Returned to normal',
      tone: 'warning',
    })
    expect(byId['temp_low']).toMatchObject({
      stateLabel: 'Normal',
      tone: 'normal',
    })
    expect(vm.conditionsSummary).toBe('1 active · 1 returned to normal')
  })

  it('names each condition in plain words, whatever the node calls it', () => {
    const vm = toEnvSensorDetailViewModel(envSensorState())
    expect(vm.conditions.map(c => c.label)).toEqual([
      'High temperature',
      'Low temperature',
      'High humidity',
      'Low humidity',
      'Sensor board not responding',
    ])
  })

  it('summarises a quiet sensor as all normal', () => {
    expect(toEnvSensorDetailViewModel(envSensorState()).conditionsSummary).toBe(
      'All normal'
    )
  })
})

describe('toEnvSensorDetailViewModel — Thread uplink', () => {
  it('formats the uplink of a child node', () => {
    const vm = toEnvSensorDetailViewModel(envSensorState())
    expect(vm.uplink).toEqual({
      role: { label: 'Child', tone: 'normal' },
      rows: [
        { label: 'RLOC16', value: '0x4c01', mono: true },
        { label: 'Extended address', value: '1a2b3c4d5e6f7081', mono: true },
        { label: 'Parent', value: '0x4c00', mono: true },
        {
          label: 'Parent extended address',
          value: '0011223344556677',
          mono: true,
        },
        { label: 'Border router', value: '0x0400', mono: true },
        { label: 'Path cost', value: '2' },
        { label: 'RSSI', value: '-67\u00a0dBm' },
        { label: 'Link margin', value: '33\u00a0dB' },
      ],
    })
  })

  it('calls a router uplink its next hop and normalises short addresses to 0xhhhh', () => {
    const vm = toEnvSensorDetailViewModel(
      envSensorState({
        uplink: threadUplink({
          role: 'router',
          rloc16: '0x4C00',
          parentRloc16: 'a400',
        }),
      })
    )
    expect(vm.uplink?.role).toEqual({ label: 'Router', tone: 'normal' })
    const rows = Object.fromEntries(
      vm.uplink!.rows.map(r => [r.label, r.value])
    )
    expect(rows['RLOC16']).toBe('0x4c00')
    expect(rows['Next hop']).toBe('0xa400')
    expect(rows['Next hop extended address']).toBeDefined()
  })

  it('flags a detached node and em-dashes readings it did not report', () => {
    const vm = toEnvSensorDetailViewModel(
      envSensorState({
        uplink: threadUplink({
          role: 'detached',
          parentRloc16: null,
          rssiDbm: null,
          linkMarginDb: null,
          pathCost: null,
        }),
      })
    )
    expect(vm.uplink?.role).toEqual({ label: 'Detached', tone: 'warning' })
    const rows = Object.fromEntries(
      vm.uplink!.rows.map(r => [r.label, r.value])
    )
    expect(rows).toMatchObject({
      Parent: '—',
      RSSI: '—',
      'Link margin': '—',
      'Path cost': '—',
    })
  })

  it('is null when the node has not reported an uplink', () => {
    expect(
      toEnvSensorDetailViewModel(envSensorState({ uplink: null })).uplink
    ).toBeNull()
  })
})

describe('toEnvSensorDetailViewModel — BLE sensors', () => {
  it('formats each sensor the node hears', () => {
    const [tag, climate] = toEnvSensorDetailViewModel(envSensorState())
      .bleSensors
    expect(tag).toEqual({
      address: 'c2:4e:5a:00:01:11',
      temperature: '23.1\u00a0°C',
      humidity: '—',
      battery: '90\u00a0% · 2.95\u00a0V',
      batteryTone: 'neutral',
      signal: '-62\u00a0dBm',
      heard: '20 s ago',
    })
    expect(climate).toMatchObject({
      humidity: '48\u00a0%RH',
      battery: '15\u00a0%',
      batteryTone: 'warning',
      heard: '2 min ago',
    })
  })

  it('shows a temperature in the site unit, and dashes what a sensor did not send', () => {
    const [row] = toBleSensorRows(
      [
        bleSensor({
          temperature: 20,
          batteryPct: null,
          batteryVolts: null,
          ageS: 0,
        }),
      ],
      'F'
    )
    expect(row).toMatchObject({
      temperature: '68.0\u00a0°F',
      battery: '—',
      batteryTone: 'neutral',
      heard: 'Just now',
    })
  })

  it('is empty for a node that reports none', () => {
    expect(
      toEnvSensorDetailViewModel(envSensorState({ bleSensors: [] })).bleSensors
    ).toEqual([])
  })
})

describe('toEnvSensorTrendViewModel', () => {
  const thresholds = envSensorState()

  it('plots the samples, oldest to newest, against the high thresholds', () => {
    const trends: EnvironmentTrendsResponse = {
      periodHours: 24,
      temperature: [18, 19],
      humidity: [50, 51],
      samples: [
        {
          at: new Timestamp('2026-09-22T12:00:00Z'),
          airTemp: 21,
          humidity: 40,
        },
        {
          at: new Timestamp('2026-09-22T12:10:00Z'),
          airTemp: 22,
          humidity: null,
        },
        {
          at: new Timestamp('2026-09-22T12:20:00Z'),
          airTemp: 23,
          humidity: 42,
        },
      ],
    }
    const vm = toEnvSensorTrendViewModel(trends, thresholds)
    expect(vm.source).toBe('samples')
    expect(vm.caption).toBe('Last 20 min · 3 readings')
    expect(vm.newestAt).toBe(Date.parse('2026-09-22T12:20:00Z'))
    expect(vm.trend.temperature.series.map(p => p.value)).toEqual([21, 22, 23])
    expect(vm.trend.humidity.series.map(p => p.value)).toEqual([40, 42])
    expect(vm.trend.temperature.high).toBe(30)
    expect(vm.trend.humidity.high).toBe(80)
  })

  it('falls back to the hourly averages when there are too few samples', () => {
    const trends: EnvironmentTrendsResponse = {
      periodHours: 24,
      temperature: [18, 19, 20],
      humidity: [50, 52],
      samples: [
        {
          at: new Timestamp('2026-09-22T12:00:00Z'),
          airTemp: 21,
          humidity: 40,
        },
      ],
    }
    const vm = toEnvSensorTrendViewModel(trends, thresholds)
    expect(vm.source).toBe('hourly')
    expect(vm.caption).toBe('Hourly averages · last 24 h')
    expect(vm.newestAt).toBeNull()
    expect(vm.trend.temperature.series.map(p => p.value)).toEqual([18, 19, 20])
    expect(vm.trend.humidity.series.map(p => p.value)).toEqual([50, 52])
  })

  it("reads the Readings card's live value as Now, not the newest sample", () => {
    const trends: EnvironmentTrendsResponse = {
      periodHours: 24,
      temperature: [],
      humidity: [],
      samples: [
        {
          at: new Timestamp('2026-09-22T12:00:00Z'),
          airTemp: 22.6,
          humidity: 60,
        },
        {
          at: new Timestamp('2026-09-22T12:10:00Z'),
          airTemp: 22.7,
          humidity: 61,
        },
      ],
    }
    const sensor = envSensorState({ airTemp: 22.9, humidity: 63 })
    const detail = toEnvSensorDetailViewModel(sensor)
    const vm = toEnvSensorTrendViewModel(trends, sensor)
    expect(vm.trend.humidity.currentLabel).toBe(`${detail.humidity.value} %RH`)
    expect(vm.trend.temperature.currentLabel).toBe(
      `${detail.temperature.value} °C`
    )
    expect(vm.trend.humidity.series.map(p => p.value)).toEqual([60, 61])
  })

  it('keeps the newest sample as Now when the sensor is faulted', () => {
    const trends: EnvironmentTrendsResponse = {
      periodHours: 24,
      temperature: [],
      humidity: [],
      samples: [
        {
          at: new Timestamp('2026-09-22T12:00:00Z'),
          airTemp: 22.6,
          humidity: 60,
        },
        {
          at: new Timestamp('2026-09-22T12:10:00Z'),
          airTemp: 22.7,
          humidity: 61,
        },
      ],
    }
    const vm = toEnvSensorTrendViewModel(
      trends,
      envSensorState({ sensorOk: false, airTemp: 40, humidity: 99 })
    )
    expect(vm.trend.humidity.currentLabel).toBe('61 %RH')
    expect(vm.trend.temperature.currentLabel).toBe('22.7 °C')
  })

  it('is empty when the sensor has no history yet', () => {
    const vm = toEnvSensorTrendViewModel(
      { periodHours: 24, temperature: [], humidity: [], samples: [] },
      thresholds
    )
    expect(vm.source).toBe('none')
    expect(vm.trend.temperature.hasSeries).toBe(false)
    expect(vm.trend.humidity.hasSeries).toBe(false)
  })
})
