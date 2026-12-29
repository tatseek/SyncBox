/**
 * Uploads, downloads, deletions, renames and conflicts (spec 20, page 6).
 *
 * Pages through the server's cursor rather than asking for everything: an
 * account that has been synchronizing for a month has more history than a
 * browser should be asked to hold, and the cursor is exact across sync
 * roots in a way an offset is not.
 */

import { useCallback, useEffect, useState } from 'react'
import { Link } from 'react-router-dom'

import { api } from '../api/client'
import type { ActivityCursor, ActivityEntry, ChangeEventType } from '../api/types'
import { bytes, relative } from '../components/format'
import { Badge, Button, Empty, Failed, Loading, Panel, Table } from '../components/ui'
import { useAsync } from '../components/useAsync'

const PAGE = 50

export function EventBadge({ type }: { type: ChangeEventType }) {
  const tone = { create: 'good', update: 'info', rename: 'warn', delete: 'bad' } as const
  const label = { create: 'created', update: 'updated', rename: 'renamed', delete: 'deleted' }
  return <Badge tone={tone[type]}>{label[type]}</Badge>
}

export function Activity() {
  const roots = useAsync(() => api.syncRoots(), [])
  const [rootId, setRootId] = useState<string>('')

  const [entries, setEntries] = useState<ActivityEntry[]>([])
  const [cursor, setCursor] = useState<ActivityCursor | undefined>()
  const [hasMore, setHasMore] = useState(false)
  const [loading, setLoading] = useState(true)
  const [error, setError] = useState<unknown>(null)

  const loadFirstPage = useCallback(async () => {
    setLoading(true)
    setError(null)
    try {
      const page = await api.activity({ syncRootId: rootId || undefined, limit: PAGE })
      setEntries(page.activity)
      setCursor(page.next)
      setHasMore(page.has_more)
    } catch (cause) {
      setError(cause)
    } finally {
      setLoading(false)
    }
  }, [rootId])

  useEffect(() => {
    void loadFirstPage()
  }, [loadFirstPage])

  async function loadMore() {
    if (!cursor) return
    setLoading(true)
    try {
      const page = await api.activity({ syncRootId: rootId || undefined, limit: PAGE, cursor })
      // Appended, never merged by id: the cursor guarantees the server
      // does not repeat an entry, so deduplicating here would only hide a
      // bug if it ever did.
      setEntries((previous) => [...previous, ...page.activity])
      setCursor(page.next)
      setHasMore(page.has_more)
    } catch (cause) {
      setError(cause)
    } finally {
      setLoading(false)
    }
  }

  return (
    <Panel
      title="Activity"
      action={
        <select
          value={rootId}
          onChange={(e) => setRootId(e.target.value)}
          className="rounded border border-edge bg-surface-sunken px-2 py-1 text-xs text-ink-dim"
          aria-label="Filter by folder"
        >
          <option value="">All folders</option>
          {roots.data?.sync_roots.map((root) => (
            <option key={root.id} value={root.id}>
              {root.name}
            </option>
          ))}
        </select>
      }
    >
      {error ? (
        <Failed error={error} onRetry={() => void loadFirstPage()} />
      ) : loading && entries.length === 0 ? (
        <Loading label="Reading the change feed" />
      ) : entries.length === 0 ? (
        <Empty>No changes recorded{rootId ? ' in this folder' : ''} yet.</Empty>
      ) : (
        <>
          <Table
            head={
              <tr>
                <th className="px-4 py-2 font-medium">What</th>
                <th className="px-4 py-2 font-medium">Path</th>
                <th className="px-4 py-2 font-medium">Folder</th>
                <th className="px-4 py-2 font-medium">Device</th>
                <th className="px-4 py-2 text-right font-medium">Size</th>
                <th className="px-4 py-2 text-right font-medium">When</th>
              </tr>
            }
          >
            {entries.map((entry) => (
              <tr key={`${entry.sync_root_id}-${entry.event_seq}`} className="hover:bg-surface-raised/50">
                <td className="px-4 py-2">
                  <EventBadge type={entry.event_type} />
                </td>
                <td className="mono px-4 py-2">
                  <Link to={`/files/${entry.file_id}`} className="text-ink-dim hover:text-ink hover:underline">
                    {entry.path}
                  </Link>
                  {entry.old_path && (
                    // A rename is the one event whose meaning needs two
                    // paths; showing only the new one loses what moved.
                    <span className="ml-2 text-xs text-ink-faint">from {entry.old_path}</span>
                  )}
                </td>
                <td className="px-4 py-2 text-ink-faint">{entry.sync_root_name}</td>
                <td className="px-4 py-2 text-ink-faint">
                  {entry.device_name ?? <span className="text-ink-faint/60">—</span>}
                </td>
                <td className="px-4 py-2 text-right tabular-nums text-ink-faint">
                  {entry.size_bytes === undefined ? '—' : bytes(entry.size_bytes)}
                </td>
                <td
                  className="px-4 py-2 text-right text-ink-faint"
                  title={new Date(entry.created_at * 1000).toLocaleString()}
                >
                  {relative(entry.created_at)}
                </td>
              </tr>
            ))}
          </Table>

          <footer className="flex items-center justify-between border-t border-edge px-4 py-3 text-xs text-ink-faint">
            <span>
              {entries.length} {entries.length === 1 ? 'change' : 'changes'} shown
            </span>
            {hasMore && (
              <Button onClick={() => void loadMore()} disabled={loading}>
                {loading ? 'Loading…' : 'Load more'}
              </Button>
            )}
          </footer>
        </>
      )}
    </Panel>
  )
}
