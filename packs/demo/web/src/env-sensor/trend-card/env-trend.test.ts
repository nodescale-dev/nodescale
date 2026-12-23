// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

import { describe, expect, it } from 'vitest'
import { Timestamp } from '@iot/ui/shared/lib/timestamp'
import { toEnvTrendViewModel } from './env-trend.vm'
import type { EnvReading, EnvThresholds } from './env-trend.vm'
import {
  periodHoursOf,
  pickEnvSensor,
  toEnvReadings,
  toEnvThresholds,
} from './env-trend.build'
import type {
  EnvironmentTrendsResponse,
  EnvSensorViewModel,
} from '@iot/web-platform/shared/api/generated/types.gen'

const THRESHOLDS: EnvThresholds = {
  tempHighC: 60,
  tempLowC: -20,
  humidityHighPct: 85,
  humidityLowPct: 15,
}

describe('toEnvTrendViewModel', () => {
  it('is empty when there are no readings', () => {
    const vm = toEnvTrendViewModel({ readings: [] })
    expect(vm.isEmpty).toBe(true)
    expect(vm.temperature.currentLabel).toBe('—')
    expect(vm.humidity.currentLabel).toBe('—')
    expect(vm.temperature.hasSeries).toBe(false)
  })

  it('converts readings and thresholds to °F on an Imperial site', () => {
    const readings: EnvReading[] = [
      { hoursAgo: 1, tempC: 20, humidityPct: 40 },
      { hoursAgo: 0, tempC: 25, humidityPct: 40 },
    ]
    const vm = toEnvTrendViewModel({
      readings,
      thresholds: THRESHOLDS,
      temperatureUnit: 'F',
    })
    expect(vm.temperature.series.map(p => p.value)).toEqual([68, 77])
    expect(vm.temperature.currentLabel).toBe('77.0 °F')
    expect(vm.temperature.high).toBe(140)
    expect(vm.temperature.low).toBe(-4)
    expect(vm.humidity.unit).toBe('%RH')
  })

  it('orders the series oldest → newest and reports the newest as current', () => {
    const readings: EnvReading[] = [
      { hoursAgo: 0, tempC: 25, humidityPct: 40 },
      { hoursAgo: 2, tempC: 21, humidityPct: 44 },
      { hoursAgo: 1, tempC: 23, humidityPct: 42 },
    ]
    const vm = toEnvTrendViewModel({ readings, thresholds: THRESHOLDS })
    expect(vm.temperature.series.map(p => p.value)).toEqual([21, 23, 25])
    expect(vm.temperature.current).toBe(25)
    expect(vm.temperature.currentLabel).toBe('25.0 °C')
    expect(vm.humidity.currentLabel).toBe('40 %RH')
  })

  it('takes a live reading as current, in the site unit, and classifies it', () => {
    const readings: EnvReading[] = [
      { hoursAgo: 1, tempC: 21, humidityPct: 60 },
      { hoursAgo: 0, tempC: 25, humidityPct: 61 },
    ]
    const vm = toEnvTrendViewModel({
      readings,
      thresholds: { ...THRESHOLDS, humidityHighPct: 62 },
      temperatureUnit: 'F',
      latest: { tempC: 26, humidityPct: 63 },
    })
    // The line still ends at the newest sample; only "current" moves.
    expect(vm.humidity.series.map(p => p.value)).toEqual([60, 61])
    expect(vm.humidity.currentLabel).toBe('63 %RH')
    expect(vm.humidity.status).toBe('high')
    expect(vm.temperature.currentLabel).toBe('78.8 °F')
  })

  it('keeps the newest sample as current when the live reading is missing', () => {
    const readings: EnvReading[] = [
      { hoursAgo: 1, tempC: 21, humidityPct: 60 },
      { hoursAgo: 0, tempC: 25, humidityPct: 61 },
    ]
    const vm = toEnvTrendViewModel({
      readings,
      thresholds: THRESHOLDS,
      latest: { tempC: null, humidityPct: Number.NaN },
    })
    expect(vm.temperature.currentLabel).toBe('25.0 °C')
    expect(vm.humidity.currentLabel).toBe('61 %RH')
  })

  it('applies a deadband hold filter to suppress sub-deadband jitter', () => {
    const readings: EnvReading[] = [
      { hoursAgo: 3, tempC: 20.0, humidityPct: null },
      { hoursAgo: 2, tempC: 20.1, humidityPct: null }, // < 0.2 → held
      { hoursAgo: 1, tempC: 20.15, humidityPct: null }, // < 0.2 → held
      { hoursAgo: 0, tempC: 20.5, humidityPct: null }, // >= 0.2 → moves
    ]
    const vm = toEnvTrendViewModel({ readings, tempDeadbandC: 0.2 })
    expect(vm.temperature.series.map(p => p.value)).toEqual([
      20.0, 20.0, 20.0, 20.5,
    ])
  })

  it('classifies status against thresholds', () => {
    const high = toEnvTrendViewModel({
      readings: [{ hoursAgo: 0, tempC: 66, humidityPct: 90 }],
      thresholds: THRESHOLDS,
    })
    expect(high.temperature.status).toBe('high')
    expect(high.temperature.statusLabel).toBe('High')
    expect(high.humidity.status).toBe('high')

    const low = toEnvTrendViewModel({
      readings: [{ hoursAgo: 0, tempC: -25, humidityPct: 10 }],
      thresholds: THRESHOLDS,
    })
    expect(low.temperature.status).toBe('low')
    expect(low.humidity.status).toBe('low')

    const normal = toEnvTrendViewModel({
      readings: [{ hoursAgo: 0, tempC: 22, humidityPct: 45 }],
      thresholds: THRESHOLDS,
    })
    expect(normal.temperature.status).toBe('normal')
  })

  it('reports unknown status without thresholds and drops non-finite samples', () => {
    const vm = toEnvTrendViewModel({
      readings: [
        { hoursAgo: 1, tempC: NaN, humidityPct: null },
        { hoursAgo: 0, tempC: 22, humidityPct: null },
      ],
    })
    expect(vm.temperature.status).toBe('unknown')
    expect(vm.temperature.series).toHaveLength(1)
  })

  it('carries a period label only when the span is positive', () => {
    expect(
      toEnvTrendViewModel({ readings: [], periodHours: 24 }).periodLabel
    ).toBe('last 24h')
    expect(
      toEnvTrendViewModel({ readings: [], periodHours: 0.2 }).periodLabel
    ).toBe('last 12 min')
    expect(toEnvTrendViewModel({ readings: [] }).periodLabel).toBeNull()
  })
})

describe('pickEnvSensor / toEnvThresholds / toEnvReadings', () => {
  const sensor: EnvSensorViewModel = {
    airTemp: 22.5,
    humidity: 44,
    sensorOk: true,
    tempHigh: 60,
    tempLow: -20,
    humHigh: 85,
    humLow: 15,
    alarmHyst: 2,
    conditions: [],
    uplink: null,
    bleSensors: [],
  }

  const NOW = Date.parse('2026-10-06T12:00:00Z')

  const trends: EnvironmentTrendsResponse = {
    periodHours: 24,
    temperature: [21],
    humidity: [43],
    samples: [
      { at: new Timestamp('2026-10-06T11:30:00Z'), airTemp: 21, humidity: 42 },
      {
        at: new Timestamp('2026-10-06T11:45:00Z'),
        airTemp: null,
        humidity: 43,
      },
      {
        at: new Timestamp('2026-10-06T12:00:00Z'),
        airTemp: 22.5,
        humidity: 44,
      },
    ],
  }

  it('picks the first environmental sensor, not the first device', () => {
    const items = [
      { kind: 'generic', id: 'a' },
      { kind: 'env_sensor', id: 'b' },
      { kind: 'env_sensor', id: 'c' },
    ]
    expect(pickEnvSensor(items)?.id).toBe('b')
    expect(pickEnvSensor([{ kind: 'generic', id: 'a' }])).toBeUndefined()
  })

  it('reads the alarm thresholds from the view model', () => {
    expect(toEnvThresholds(sensor)).toEqual(THRESHOLDS)
  })

  it('returns all-null thresholds without a sensor', () => {
    const t = toEnvThresholds(undefined)
    expect(t.tempHighC).toBeNull()
    expect(t.humidityHighPct).toBeNull()
  })

  it('times each sample against now, oldest first, keeping gaps', () => {
    const readings = toEnvReadings(trends, sensor, NOW)
    expect(readings).toEqual([
      { hoursAgo: 0.5, tempC: 21, humidityPct: 42 },
      { hoursAgo: 0.25, tempC: null, humidityPct: 43 },
      { hoursAgo: 0, tempC: 22.5, humidityPct: 44 },
    ])
    expect(periodHoursOf(readings)).toBe(0.5)
  })

  it('falls back to the live reading when there are no samples yet', () => {
    const empty = { ...trends, samples: [] }
    expect(toEnvReadings(empty, sensor, NOW)).toEqual([
      { hoursAgo: 0, tempC: 22.5, humidityPct: 44 },
    ])
    expect(toEnvReadings(undefined, sensor, NOW)).toHaveLength(1)
  })

  it('produces no readings when neither samples nor a live reading exist', () => {
    const blank = { ...sensor, airTemp: null, humidity: null }
    expect(toEnvReadings(undefined, blank, NOW)).toHaveLength(0)
    expect(toEnvReadings(undefined, undefined, NOW)).toHaveLength(0)
  })
})
