// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/**
 * A Thread mesh's joiners: the nodes its commissioner was asked to admit,
 * adding one by its EUI-64 and joining code, and removing one.
 *
 * The list is read again every few seconds while a node is waiting, so the
 * card shows it joined soon after it registers. The add sends the joining
 * code once and keeps it nowhere.
 */

import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query'

import { fetchResource, mutateResource } from '../../../shared/lib/api-client'
import {
  zThreadJoiner,
  zThreadJoinerList,
  zThreadJoinerRemoved,
} from '../../../shared/api/generated/zod.gen'
import {
  hasWaitingJoiner,
  type JoinerAdd,
} from '../model/thread-joiners.presenters'

/** How often the list is read while a node is waiting to join. */
export const JOINERS_POLL_MS = 5000

export const threadJoinerKeys = {
  list: (radio: string) => ['mesh-settings', radio, 'thread-joiners'] as const,
}

function joinersPath(radio: string): string {
  return `/gateway/meshes/${encodeURIComponent(radio)}/joiners`
}

/** The nodes this gateway asked the radio's commissioner to admit, and the commissioner's state. */
export function useThreadJoiners(radio: string, enabled: boolean) {
  return useQuery({
    queryKey: threadJoinerKeys.list(radio),
    queryFn: () => fetchResource(joinersPath(radio), zThreadJoinerList),
    enabled,
    refetchInterval: query =>
      hasWaitingJoiner(query.state.data) ? JOINERS_POLL_MS : false,
  })
}

/**
 * Admit one node, by its factory EUI-64 and joining code, for a window.
 *
 * The mutation's variables hold the code, so the mutation cache drops them as
 * soon as no form watches it (`gcTime: 0`); the form resets it on success.
 */
export function useAddThreadJoiner(radio: string) {
  const queryClient = useQueryClient()
  return useMutation({
    gcTime: 0,
    mutationFn: (body: JoinerAdd) =>
      mutateResource(joinersPath(radio), 'POST', zThreadJoiner, body),
    onSuccess: () => {
      void queryClient.invalidateQueries({
        queryKey: threadJoinerKeys.list(radio),
      })
    },
  })
}

/** Stop admitting a node, and take it off the list. */
export function useRemoveThreadJoiner(radio: string) {
  const queryClient = useQueryClient()
  return useMutation({
    mutationFn: (eui64: string) =>
      mutateResource(
        `${joinersPath(radio)}/${encodeURIComponent(eui64)}`,
        'DELETE',
        zThreadJoinerRemoved
      ),
    onSettled: () => {
      void queryClient.invalidateQueries({
        queryKey: threadJoinerKeys.list(radio),
      })
    },
  })
}
