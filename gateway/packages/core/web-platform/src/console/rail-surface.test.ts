// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * The parts an app's own navigation rail is built from stay public.
 *
 * The console's rail is `consoleNav` with `buildConsoleRoutes`. An app that
 * draws a rail of its own instead builds it from the parts below, imported by
 * their public paths: a removed or renamed one fails here, not in that app's
 * build after a release.
 */

import { describe, expect, it } from 'vitest'

import type {
  NavContext,
  NavSection,
  NavSectionItem,
} from '@iot/web-platform/device-registry'
import { zServedNodeDetail } from '@iot/web-platform/shared/api'
import {
  devicePath,
  prefetchRoute,
  useNavigationContext,
} from '@iot/web-platform/shared/lib'
import {
  getNavHeader,
  RailDock,
  registerNavHeader,
  RouteProgressBar,
  SkipLink,
  useNavCollapsedSuffixes,
  useProfileMenu,
} from '@iot/web-platform/shared/ui'
import { AlarmCountBadge } from '@iot/web-platform/shared/ui/alarm-count-badge'
import { useModuleNavSections } from '@iot/web-platform/shared/ui/use-module-nav'
import { consoleNav } from '@iot/web-platform/console'

describe('the parts of an app-drawn rail', () => {
  it('are exported by their public paths', () => {
    const parts: Record<string, unknown> = {
      AlarmCountBadge,
      consoleNav,
      devicePath,
      getNavHeader,
      prefetchRoute,
      RailDock,
      registerNavHeader,
      RouteProgressBar,
      SkipLink,
      useModuleNavSections,
      useNavCollapsedSuffixes,
      useNavigationContext,
      useProfileMenu,
      zServedNodeDetail,
    }
    for (const [name, part] of Object.entries(parts)) {
      expect(part, name).toBeDefined()
    }
  })

  it('type a rail section and its items', () => {
    const item: NavSectionItem | undefined = undefined
    const section: NavSection | undefined = undefined
    const context: NavContext | undefined = undefined
    expect([item, section, context]).toEqual([undefined, undefined, undefined])
  })
})
