/**
 * Account, synchronization errors, and signing out (spec 20, page 7).
 *
 * The error list lives here rather than on a page of its own because it is
 * where you go when something is wrong, and because an empty error list is
 * not worth a navigation entry of its own. The overview links straight to
 * it when there is something to see.
 */

import { useState } from 'react'

import { ApiError, api } from '../api/client'
import type { SyncError } from '../api/types'
import { useAuth } from '../auth/AuthContext'
import { dateTime, relative } from '../components/format'
import { Badge, Button, Empty, Failed, Loading, Panel, Table } from '../components/ui'
import { useAsync } from '../components/useAsync'

const kindTone = {
  unauthorized: 'bad',
  transport: 'warn',
  protocol: 'bad',
  local_io: 'warn',
  state_store: 'bad',
  configuration: 'warn',
  conflict: 'info',
} as const

export function Settings() {
  const { signOut } = useAuth()
  const [includeResolved, setIncludeResolved] = useState(false)
  const errors = useAsync(() => api.errors(includeResolved), [includeResolved])

  const [working, setWorking] = useState(false)
  const [problem, setProblem] = useState<string | null>(null)

  async function resolve(error: SyncError) {
    setWorking(true)
    setProblem(null)
    try {
      await api.resolveError(error.id)
      errors.reload()
    } catch (cause) {
      setProblem(cause instanceof ApiError ? cause.message : 'could not dismiss that error')
    } finally {
      setWorking(false)
    }
  }

  async function resolveAll() {
    setWorking(true)
    setProblem(null)
    try {
      await api.resolveAllErrors()
      errors.reload()
    } catch (cause) {
      setProblem(cause instanceof ApiError ? cause.message : 'could not dismiss those errors')
    } finally {
      setWorking(false)
    }
  }

  const list = errors.data?.errors ?? []
  const open = list.filter((error) => !error.resolved)

  return (
    <div className="space-y-6">
      {problem && (
        <p className="rounded border border-red-900/60 bg-red-950/40 px-4 py-2 text-sm text-red-200" role="alert">
          {problem}
        </p>
      )}

      <Panel
        title="Synchronization errors"
        action={
          <div className="flex items-center gap-3">
            <label className="flex items-center gap-2 text-xs text-ink-faint">
              <input
                type="checkbox"
                checked={includeResolved}
                onChange={(e) => setIncludeResolved(e.target.checked)}
                className="accent-[var(--color-accent)]"
              />
              Show dismissed
            </label>
            {open.length > 0 && (
              <Button onClick={() => void resolveAll()} disabled={working}>
                Dismiss all
              </Button>
            )}
          </div>
        }
      >
        {errors.loading && !errors.data ? (
          <Loading />
        ) : errors.error ? (
          <Failed error={errors.error} onRetry={errors.reload} />
        ) : list.length === 0 ? (
          <Empty>Nothing is failing. Devices report problems here as they hit them.</Empty>
        ) : (
          <Table
            head={
              <tr>
                <th className="px-4 py-2 font-medium">Problem</th>
                <th className="px-4 py-2 font-medium">Where</th>
                <th className="px-4 py-2 text-right font-medium">Times</th>
                <th className="px-4 py-2 text-right font-medium">Last seen</th>
                <th className="px-4 py-2 text-right font-medium"> </th>
              </tr>
            }
          >
            {list.map((error) => (
              <tr key={error.id} className={error.resolved ? 'opacity-50' : 'hover:bg-surface-raised/50'}>
                <td className="px-4 py-2">
                  <div className="flex items-center gap-2">
                    <Badge tone={kindTone[error.kind]}>{error.kind.replace('_', ' ')}</Badge>
                    <span className="text-ink-dim">{error.operation}</span>
                  </div>
                  <p className="mt-1 max-w-prose text-xs text-ink-faint">{error.message}</p>
                </td>
                <td className="mono px-4 py-2 text-xs text-ink-faint">
                  {error.relative_path ?? <span className="font-sans">whole folder</span>}
                </td>
                <td className="px-4 py-2 text-right tabular-nums text-ink-dim">
                  {/* A high count is the signal that something is stuck in a
                      retry loop rather than having failed once. */}
                  {error.attempts > 1 ? <Badge tone="warn">{error.attempts}</Badge> : error.attempts}
                </td>
                <td className="px-4 py-2 text-right text-ink-faint" title={dateTime(error.last_seen_at)}>
                  {relative(error.last_seen_at)}
                </td>
                <td className="px-4 py-2 text-right">
                  {!error.resolved && (
                    <Button onClick={() => void resolve(error)} disabled={working}>
                      Dismiss
                    </Button>
                  )}
                </td>
              </tr>
            ))}
          </Table>
        )}
      </Panel>

      <Panel title="Synchronization">
        <dl className="divide-y divide-edge/60 text-sm">
          <Item
            term="Conflicts"
            detail="When two devices change the same file from the same starting point, both versions are kept. The later one is saved beside the original with a conflict name, and appears in the file list like any other file."
          />
          <Item
            term="Version history"
            detail="Every content change is kept, including after a delete. Nothing is removed by synchronizing, so an older version can always be restored from the file's history page."
          />
          <Item
            term="Polling"
            detail="Clients poll the change feed rather than holding a socket open. A change made on one machine reaches another within one poll interval, which the client sets."
          />
        </dl>
      </Panel>

      <Panel title="Account">
        <div className="flex items-center justify-between px-4 py-3">
          <p className="text-sm text-ink-dim">
            Signing out revokes this browser's refresh token. Your other devices keep working.
          </p>
          <Button variant="danger" onClick={() => void signOut()}>
            Sign out
          </Button>
        </div>
      </Panel>
    </div>
  )
}

function Item({ term, detail }: { term: string; detail: string }) {
  return (
    <div className="px-4 py-3">
      <dt className="text-ink">{term}</dt>
      <dd className="mt-0.5 max-w-prose text-xs text-ink-faint">{detail}</dd>
    </div>
  )
}
