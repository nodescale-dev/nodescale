// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * The environmental sensor's view-model fixtures for tests, on the console's
 * generic device fixture. Typed against the generated types, so a fixture
 * that drifts from the backend fails here.
 */
import { genericDevice } from '@iot/web-platform/console/test-utils'
import type {
  BleSensorViewModel,
  EnvSensorViewModel,
  EnvSensorNodeViewModel,
  ThreadUplinkViewModel,
} from '@iot/web-platform/shared/api/generated/types.gen'

export function threadUplink(
  overrides: Partial<ThreadUplinkViewModel> = {}
): ThreadUplinkViewModel {
  return {
    role: 'child',
    rloc16: '0x4c01',
    extAddr: '1a2b3c4d5e6f7081',
    parentRloc16: '0x4c00',
    parentExtAddr: '0011223344556677',
    borderRouterRloc16: '0x0400',
    pathCost: 2,
    rssiDbm: -67,
    linkMarginDb: 33,
    ...overrides,
  }
}

export function bleSensor(
  overrides: Partial<BleSensorViewModel> = {}
): BleSensorViewModel {
  return {
    address: 'c2:4e:5a:00:01:11',
    temperature: 23.14,
    humidity: null,
    batteryPct: 90,
    batteryVolts: 2.95,
    rssiDbm: -62,
    ageS: 20,
    ...overrides,
  }
}

export function envSensorState(
  overrides: Partial<EnvSensorViewModel> = {}
): EnvSensorViewModel {
  return {
    airTemp: 22.5,
    humidity: 44,
    sensorOk: true,
    tempHigh: 30,
    tempLow: 5,
    humHigh: 80,
    humLow: 20,
    alarmHyst: 1,
    conditions: [
      {
        id: 'temp_high',
        label: 'Temperature high',
        active: false,
        returnedToNormal: false,
      },
      {
        id: 'temp_low',
        label: 'Temperature low',
        active: false,
        returnedToNormal: false,
      },
      {
        id: 'hum_high',
        label: 'Humidity high',
        active: false,
        returnedToNormal: false,
      },
      {
        id: 'hum_low',
        label: 'Humidity low',
        active: false,
        returnedToNormal: false,
      },
      {
        id: 'board_absent',
        label: 'Sensor board absent',
        active: false,
        returnedToNormal: false,
      },
    ],
    uplink: threadUplink(),
    bleSensors: [
      bleSensor(),
      bleSensor({
        address: 'c2:4e:5a:00:01:22',
        temperature: 21.4,
        humidity: 48,
        batteryPct: 15,
        batteryVolts: null,
        rssiDbm: -71,
        ageS: 120,
      }),
    ],
    ...overrides,
  }
}

export function envSensorDevice(
  overrides: Partial<Omit<EnvSensorNodeViewModel, 'kind'>> = {}
): EnvSensorNodeViewModel {
  return {
    ...genericDevice({
      id: 'node-1',
      name: 'Server Room',
      macAddress: 'env-1',
    }),
    kind: 'env_sensor',
    envSensor: envSensorState(),
    ...overrides,
  }
}
