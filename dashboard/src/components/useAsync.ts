/**
 * Load-once-and-report, with the two things a naive version gets wrong.
 *
 * A response that arrives after the component has gone is dropped rather
 * than written into unmounted state, and a slower earlier request cannot
 * overwrite a faster later one -- which is what makes a filter flicker
 * back to the previous selection a moment after you change it.
 */

import { useCallback, useEffect, useRef, useState } from 'react'

export interface Async<T> {
  data: T | null
  error: unknown
  loading: boolean
  reload: () => void
}

export function useAsync<T>(load: () => Promise<T>, deps: unknown[]): Async<T> {
  const [data, setData] = useState<T | null>(null)
  const [error, setError] = useState<unknown>(null)
  const [loading, setLoading] = useState(true)
  const [nonce, setNonce] = useState(0)

  // Counts requests, so only the newest may write.
  const latest = useRef(0)

  useEffect(() => {
    const ticket = ++latest.current
    setLoading(true)
    setError(null)

    load()
      .then((value) => {
        if (ticket !== latest.current) return
        setData(value)
      })
      .catch((cause: unknown) => {
        if (ticket !== latest.current) return
        setError(cause)
      })
      .finally(() => {
        if (ticket !== latest.current) return
        setLoading(false)
      })

    return () => {
      // Abandon this request's result: nothing it could set is wanted now.
      if (ticket === latest.current) latest.current++
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [...deps, nonce])

  const reload = useCallback(() => setNonce((n) => n + 1), [])
  return { data, error, loading, reload }
}
