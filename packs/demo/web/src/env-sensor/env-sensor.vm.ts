// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * View model for the environmental sensor's device page: live readings, each
 * with its alarm band, alarm conditions, the Thread uplink, the BLE sensors it
 * hears, and the trend chart. Pure —
 * every formatted string and every state decision lives here so the cards only
 * render and the logic is unit-testable in the node tier.
 *
 * The sensor reports temperature in °C and relative humidity in %RH; a
 * temperature is shown in the site's unit (Settings → Site → Measurement
 * units), converted here.
 */
import type {
  BleSensorViewModel,
  EnvSensorCondition,
  EnvSensorViewModel,
  EnvironmentTrendsResponse,
  ThreadUplinkViewModel,
} from '@iot/web-platform/shared/api/generated/types.gen'
import type { LabeledValue, Tone } from '@iot/web-platform/console'
import {
  toEnvTrendViewModel,
  type EnvReading,
  type EnvTrendViewModel,
  temperatureUnitLabel,
  toSiteTemperature,
  type TemperatureUnit,
} from '@/env-sensor/trend-card/env-trend.vm'

const DASH = '—'
const HUMIDITY_UNIT = '%RH'

export interface ReadingVm {
  /** The number alone ("22.5"), or an em dash when there is no valid reading. */
  readonly value: string
  readonly unit: string
  /** Critical while one of the reading's alarm conditions is active. */
  readonly tone: Tone
  /** The reading's alarm band ("Alarms below 5.0 °C or above 30.0 °C"). */
  readonly band: string
}

export interface SensorStateVm {
  readonly label: string
  readonly tone: Tone
}

export interface ConditionVm {
  readonly id: EnvSensorCondition['id']
  readonly label: string
  readonly stateLabel: 'Active' | 'Returned to normal' | 'Normal'
  readonly tone: Tone
}

export interface UplinkVm {
  readonly role: SensorStateVm
  readonly rows: readonly LabeledValue[]
}

export interface EnvSensorDetailViewModel {
  readonly sensor: SensorStateVm
  readonly isSensorFault: boolean
  readonly temperature: ReadingVm
  readonly humidity: ReadingVm
  readonly conditions: readonly ConditionVm[]
  readonly conditionsSummary: string
  /** Null when the node has not reported where it sits in the Thread mesh. */
  readonly uplink: UplinkVm | null
  /** The BLE sensors the node hears, in the node's order; empty when none. */
  readonly bleSensors: readonly BleSensorRowVm[]
}

export interface BleSensorRowVm {
  /** The sensor's BLE address, the row's key. */
  readonly address: string
  /** "23.1 °C", or an em dash when the sensor sent none. */
  readonly temperature: string
  /** "48 %RH", or an em dash for a sensor that measures no humidity. */
  readonly humidity: string
  /** "90 % · 2.95 V", either part alone, or an em dash. */
  readonly battery: string
  /** Warning at 20 % or below, else neutral. */
  readonly batteryTone: Tone
  /** "-62 dBm". */
  readonly signal: string
  /** "Just now", "40 s ago", "4 min ago". */
  readonly heard: string
}

function isFiniteNumber(value: number | null | undefined): value is number {
  return typeof value === 'number' && Number.isFinite(value)
}

function fixed(value: number | null | undefined, decimals: number): string {
  return isFiniteNumber(value) ? value.toFixed(decimals) : DASH
}

/** A number and its unit, joined by a no-break space so a line never wraps between them. */
function withUnit(
  value: number | null | undefined,
  decimals: number,
  unit: string
): string {
  return isFiniteNumber(value)
    ? `${value.toFixed(decimals)}\u00a0${unit}`
    : DASH
}

function toSensorState(sensorOk: boolean | null): SensorStateVm {
  if (sensorOk === true) return { label: 'Sensor OK', tone: 'normal' }
  if (sensorOk === false) return { label: 'Sensor fault', tone: 'critical' }
  return { label: 'Sensor state unknown', tone: 'neutral' }
}

/**
 * Plain names for the conditions. The node's own descriptions name its internal
 * threshold properties, which mean nothing on screen; its label is kept only as
 * the fallback for a condition this screen does not know yet.
 */
const CONDITION_LABELS: Record<EnvSensorCondition['id'], string> = {
  temp_high: 'High temperature',
  temp_low: 'Low temperature',
  hum_high: 'High humidity',
  hum_low: 'Low humidity',
  board_absent: 'Sensor board not responding',
}

function toCondition(condition: EnvSensorCondition): ConditionVm {
  const base = {
    id: condition.id,
    label: CONDITION_LABELS[condition.id] ?? condition.label,
  }
  if (condition.active)
    return { ...base, stateLabel: 'Active', tone: 'critical' }
  if (condition.returnedToNormal) {
    return { ...base, stateLabel: 'Returned to normal', tone: 'warning' }
  }
  return { ...base, stateLabel: 'Normal', tone: 'normal' }
}

function summarise(conditions: readonly ConditionVm[]): string {
  const active = conditions.filter(c => c.stateLabel === 'Active').length
  const returned = conditions.filter(
    c => c.stateLabel === 'Returned to normal'
  ).length
  const parts: string[] = []
  if (active > 0) parts.push(`${active} active`)
  if (returned > 0) parts.push(`${returned} returned to normal`)
  return parts.length > 0 ? parts.join(' · ') : 'All normal'
}

const ROLE_STATE: Record<
  NonNullable<ThreadUplinkViewModel['role']>,
  SensorStateVm
> = {
  child: { label: 'Child', tone: 'normal' },
  router: { label: 'Router', tone: 'normal' },
  leader: { label: 'Leader', tone: 'normal' },
  detached: { label: 'Detached', tone: 'warning' },
  disabled: { label: 'Disabled', tone: 'warning' },
}

/** A Thread short address as `0x` + four lowercase hex digits, or an em dash. */
export function toShortAddress(value: string | null | undefined): string {
  if (!value) return DASH
  const hex = value.trim().toLowerCase().replace(/^0x/, '')
  return /^[0-9a-f]{1,4}$/.test(hex) ? `0x${hex.padStart(4, '0')}` : DASH
}

function toUplink(uplink: ThreadUplinkViewModel): UplinkVm {
  // A router's uplink is its next hop toward the border router; every other
  // role's (a child, or a node that has lost its place) is its parent.
  const routes = uplink.role === 'router' || uplink.role === 'leader'
  const hop = routes ? 'Next hop' : 'Parent'
  return {
    role: uplink.role
      ? ROLE_STATE[uplink.role]
      : { label: 'Unknown role', tone: 'neutral' },
    rows: [
      { label: 'RLOC16', value: toShortAddress(uplink.rloc16), mono: true },
      { label: 'Extended address', value: uplink.extAddr ?? DASH, mono: true },
      { label: hop, value: toShortAddress(uplink.parentRloc16), mono: true },
      {
        label: `${hop} extended address`,
        value: uplink.parentExtAddr ?? DASH,
        mono: true,
      },
      {
        label: 'Border router',
        value: toShortAddress(uplink.borderRouterRloc16),
        mono: true,
      },
      { label: 'Path cost', value: fixed(uplink.pathCost, 0) },
      { label: 'RSSI', value: withUnit(uplink.rssiDbm, 0, 'dBm') },
      { label: 'Link margin', value: withUnit(uplink.linkMarginDb, 0, 'dB') },
    ],
  }
}

function toBand(
  low: number | null,
  high: number | null,
  decimals: number,
  unit: string
): string {
  const lo = isFiniteNumber(low) ? withUnit(low, decimals, unit) : null
  const hi = isFiniteNumber(high) ? withUnit(high, decimals, unit) : null
  if (lo && hi) return `Alarms below ${lo} or above ${hi}`
  if (hi) return `Alarms above ${hi}`
  if (lo) return `Alarms below ${lo}`
  return 'No alarm thresholds set'
}

/** A battery at or below this level reads as a warning. */
const LOW_BATTERY_PCT = 20

function toHeard(ageS: number | null | undefined): string {
  if (!isFiniteNumber(ageS)) return DASH
  if (ageS < 10) return 'Just now'
  // The node drops a sensor once its age passes sens_timeout, at most 250 s.
  if (ageS < 60) return `${ageS} s ago`
  return `${Math.floor(ageS / 60)} min ago`
}

function toBattery(sensor: BleSensorViewModel): string {
  const parts = [
    isFiniteNumber(sensor.batteryPct) ? `${sensor.batteryPct}\u00a0%` : null,
    isFiniteNumber(sensor.batteryVolts)
      ? withUnit(sensor.batteryVolts, 2, 'V')
      : null,
  ].filter((p): p is string => p !== null)
  return parts.length > 0 ? parts.join(' · ') : DASH
}

/** The BLE sensors' rows, a temperature in the site's unit. */
export function toBleSensorRows(
  sensors: readonly BleSensorViewModel[] | undefined,
  temperatureUnit: TemperatureUnit = 'C'
): BleSensorRowVm[] {
  const unit = temperatureUnitLabel(temperatureUnit)
  return (sensors ?? []).map(sensor => ({
    address: sensor.address,
    temperature: withUnit(
      isFiniteNumber(sensor.temperature)
        ? toSiteTemperature(sensor.temperature, temperatureUnit)
        : null,
      1,
      unit
    ),
    humidity: withUnit(sensor.humidity, 0, HUMIDITY_UNIT),
    battery: toBattery(sensor),
    batteryTone:
      isFiniteNumber(sensor.batteryPct) &&
      sensor.batteryPct <= LOW_BATTERY_PCT
        ? 'warning'
        : 'neutral',
    signal: withUnit(sensor.rssiDbm, 0, 'dBm'),
    heard: toHeard(sensor.ageS),
  }))
}

export function toEnvSensorDetailViewModel(
  state: EnvSensorViewModel,
  temperatureUnit: TemperatureUnit = 'C'
): EnvSensorDetailViewModel {
  const TEMP_UNIT = temperatureUnitLabel(temperatureUnit)
  const t = (c: number | null): number | null =>
    c === null ? null : toSiteTemperature(c, temperatureUnit)
  const isSensorFault = state.sensorOk === false
  const conditions = state.conditions.map(toCondition)
  const isActive = (...ids: EnvSensorCondition['id'][]): boolean =>
    state.conditions.some(c => c.active && ids.includes(c.id))

  // A board that is not responding has no trustworthy reading to show; the
  // fault state stands in for the numbers rather than beside stale ones.
  const reading = (
    value: number | null,
    decimals: number,
    unit: string,
    alarmed: boolean,
    band: string
  ): ReadingVm => ({
    value: isSensorFault ? DASH : fixed(value, decimals),
    unit,
    tone: alarmed && !isSensorFault ? 'critical' : 'neutral',
    band,
  })

  return {
    sensor: toSensorState(state.sensorOk),
    isSensorFault,
    temperature: reading(
      t(state.airTemp),
      1,
      TEMP_UNIT,
      isActive('temp_high', 'temp_low'),
      toBand(t(state.tempLow), t(state.tempHigh), 1, TEMP_UNIT)
    ),
    humidity: reading(
      state.humidity,
      0,
      HUMIDITY_UNIT,
      isActive('hum_high', 'hum_low'),
      toBand(state.humLow, state.humHigh, 0, HUMIDITY_UNIT)
    ),
    conditions,
    conditionsSummary: summarise(conditions),
    uplink: state.uplink ? toUplink(state.uplink) : null,
    bleSensors: toBleSensorRows(state.bleSensors, temperatureUnit),
  }
}

// ── Trend ────────────────────────────────────────────────────────────────────

export type TrendSource = 'samples' | 'hourly' | 'none'

export interface EnvSensorTrendViewModel {
  readonly trend: EnvTrendViewModel
  readonly source: TrendSource
  /** What the chart covers ("Last 20 min · 3 readings"); null when empty. */
  readonly caption: string | null
  /**
   * When the newest sample was taken (epoch ms), which places the series on a
   * clock; null for hourly averages, which are placed in hours before now.
   */
  readonly newestAt: number | null
}

type TrendSensor = Pick<
  EnvSensorViewModel,
  | 'tempHigh'
  | 'tempLow'
  | 'humHigh'
  | 'humLow'
  | 'airTemp'
  | 'humidity'
  | 'sensorOk'
>

const MS_PER_HOUR = 3_600_000

function spanLabel(ms: number): string {
  const minutes = Math.round(ms / 60_000)
  if (minutes < 1) return '<1 min'
  if (minutes < 60) return `${minutes} min`
  const hours = Math.floor(minutes / 60)
  const rest = minutes % 60
  return rest === 0 ? `${hours} h` : `${hours} h ${rest} min`
}

function fromSamples(samples: EnvironmentTrendsResponse['samples']): {
  readings: EnvReading[]
  caption: string
  newestAt: number
} {
  const times = samples.map(s => s.at.valueOf())
  const newest = Math.max(...times)
  const oldest = Math.min(...times)
  const readings = samples.map((s, i) => ({
    hoursAgo: (newest - times[i]!) / MS_PER_HOUR,
    tempC: s.airTemp,
    humidityPct: s.humidity,
  }))
  return {
    readings,
    caption: `Last ${spanLabel(newest - oldest)} · ${samples.length} readings`,
    newestAt: newest,
  }
}

/**
 * Hourly averages, oldest first. The two series may differ in length (an hour
 * with no reading of one contributes nothing to it), so each is aligned on its
 * own newest end.
 */
function fromHourly(trends: EnvironmentTrendsResponse): EnvReading[] {
  const temps = trends.temperature.map((v, i, a) => ({
    hoursAgo: a.length - 1 - i,
    tempC: v,
    humidityPct: null,
  }))
  const hums = trends.humidity.map((v, i, a) => ({
    hoursAgo: a.length - 1 - i,
    tempC: null,
    humidityPct: v,
  }))
  return [...temps, ...hums]
}

/**
 * The trend chart's view model. Plots the sensor's recent samples when there
 * are enough to draw a line; otherwise falls back to the hourly averages. No
 * smoothing: on the device page every real movement is worth seeing.
 *
 * "Now" is the sensor's live reading, the number the Readings card shows,
 * not the newest sample: the two come from separate requests, and a page
 * showing 63 %RH beside "Now 61 %RH" reads as two sensors. A faulted sensor
 * has no trustworthy live reading, so its "Now" stays the newest sample.
 */
export function toEnvSensorTrendViewModel(
  trends: EnvironmentTrendsResponse,
  sensor: TrendSensor,
  temperatureUnit: TemperatureUnit = 'C'
): EnvSensorTrendViewModel {
  const envThresholds = {
    tempHighC: sensor.tempHigh,
    tempLowC: sensor.tempLow,
    humidityHighPct: sensor.humHigh,
    humidityLowPct: sensor.humLow,
  }
  const latest =
    sensor.sensorOk === false
      ? undefined
      : { tempC: sensor.airTemp, humidityPct: sensor.humidity }
  const build = (readings: readonly EnvReading[]): EnvTrendViewModel =>
    toEnvTrendViewModel({
      readings,
      thresholds: envThresholds,
      tempDeadbandC: 0,
      humidityDeadbandPct: 0,
      temperatureUnit,
      ...(latest ? { latest } : {}),
    })

  if (trends.samples.length >= 2) {
    const { readings, caption, newestAt } = fromSamples(trends.samples)
    return { trend: build(readings), source: 'samples', caption, newestAt }
  }
  if (trends.temperature.length >= 2 || trends.humidity.length >= 2) {
    return {
      trend: build(fromHourly(trends)),
      source: 'hourly',
      caption: `Hourly averages · last ${trends.periodHours} h`,
      newestAt: null,
    }
  }
  return { trend: build([]), source: 'none', caption: null, newestAt: null }
}
