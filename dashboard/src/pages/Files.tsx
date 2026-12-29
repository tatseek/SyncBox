/**
 * File listing and metadata (spec 20, page 3).
 *
 * The server returns a flat list of paths, which is what the sync protocol
 * works in. A folder tree is built here rather than there: it is a way of
 * reading the list, not a second source of truth about where files live.
 */

import { useMemo, useState } from 'react'
import { Link } from 'react-router-dom'

import { api } from '../api/client'
import type { FileRecord } from '../api/types'
import { dirname } from '../components/format'
import { Badge, Empty, Failed, Loading, Panel, Table } from '../components/ui'
import { useAsync } from '../components/useAsync'

export function Files() {
  const roots = useAsync(() => api.syncRoots(), [])
  const [rootId, setRootId] = useState<string>('')

  // Default to the first folder once the list arrives, rather than making
  // the user choose before the page shows anything.
  const selected = rootId || roots.data?.sync_roots[0]?.id || ''
  const files = useAsync(
    () => (selected ? api.files(selected) : Promise.resolve({ files: [] })),
    [selected],
  )

  const [filter, setFilter] = useState('')

  const shown = useMemo(() => {
    const all = files.data?.files ?? []
    const needle = filter.trim().toLowerCase()
    const matching = needle
      ? all.filter((file) => file.relative_path.toLowerCase().includes(needle))
      : all
    // Directories first, then by path, so the list reads like a tree even
    // though it is flat.
    return [...matching].sort((a, b) => {
      if (a.entry_type !== b.entry_type) return a.entry_type === 'directory' ? -1 : 1
      return a.relative_path.localeCompare(b.relative_path)
    })
  }, [files.data, filter])

  if (roots.loading && !roots.data) return <Loading label="Reading your folders" />
  if (roots.error) return <Failed error={roots.error} onRetry={roots.reload} />

  if (!roots.data || roots.data.sync_roots.length === 0) {
    return (
      <Panel title="Files">
        <Empty>
          You have no synchronized folders yet. The client creates one when you first run{' '}
          <span className="mono">syncbox-client sync</span>.
        </Empty>
      </Panel>
    )
  }

  return (
    <Panel
      title="Files"
      action={
        <div className="flex items-center gap-2">
          <input
            value={filter}
            onChange={(e) => setFilter(e.target.value)}
            placeholder="Filter by path"
            aria-label="Filter by path"
            className="w-44 rounded border border-edge bg-surface-sunken px-2 py-1 text-xs text-ink placeholder:text-ink-faint"
          />
          <select
            value={selected}
            onChange={(e) => setRootId(e.target.value)}
            className="rounded border border-edge bg-surface-sunken px-2 py-1 text-xs text-ink-dim"
            aria-label="Folder"
          >
            {roots.data.sync_roots.map((root) => (
              <option key={root.id} value={root.id}>
                {root.name}
              </option>
            ))}
          </select>
        </div>
      }
    >
      {files.loading && !files.data ? (
        <Loading />
      ) : files.error ? (
        <Failed error={files.error} onRetry={files.reload} />
      ) : shown.length === 0 ? (
        <Empty>{filter ? 'No path matches that filter.' : 'This folder is empty.'}</Empty>
      ) : (
        <Table
          head={
            <tr>
              <th className="px-4 py-2 font-medium">Path</th>
              <th className="px-4 py-2 font-medium">Kind</th>
              <th className="px-4 py-2 text-right font-medium">Moves</th>
            </tr>
          }
        >
          {shown.map((file) => (
            <FileRow key={file.id} file={file} />
          ))}
        </Table>
      )}
    </Panel>
  )
}

function FileRow({ file }: { file: FileRecord }) {
  const folder = dirname(file.relative_path)
  const name = file.relative_path.slice(folder ? folder.length + 1 : 0)

  return (
    <tr className="hover:bg-surface-raised/50">
      <td className="px-4 py-2">
        <Link to={`/files/${file.id}`} className="mono group inline-flex items-baseline gap-0 hover:underline">
          {folder && <span className="text-ink-faint">{folder}/</span>}
          <span className="text-ink-dim group-hover:text-ink">{name}</span>
        </Link>
      </td>
      <td className="px-4 py-2">
        {file.entry_type === 'directory' ? (
          <Badge>folder</Badge>
        ) : (
          <Badge tone="info">file</Badge>
        )}
      </td>
      <td className="px-4 py-2 text-right tabular-nums text-ink-faint" title="Renames and deletions of this file">
        {file.path_generation}
      </td>
    </tr>
  )
}
