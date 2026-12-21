// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

import { Text } from '@mantine/core'

import styles from './mesh-settings.module.css'

/**
 * A card's buttons, right-aligned, with what they do said beneath them. On a
 * phone they stack full width with the primary action (the last child) on top.
 */
export function ActionRow({
  note,
  single = false,
  children,
}: {
  readonly note: string
  /**
   * One action that is not a form's save: it keeps its own width at the
   * right edge on a phone, where a form's buttons stretch full width.
   */
  readonly single?: boolean
  readonly children: React.ReactNode
}): React.ReactElement {
  return (
    <div className={single ? styles.singleActionRow : styles.actionRow}>
      <div className={styles.buttons}>{children}</div>
      <Text size="xs" c="dimmed" className={styles.note}>
        {note}
      </Text>
    </div>
  )
}
