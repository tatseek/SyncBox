/**
 * The shapes the server actually sends.
 *
 * Optional fields are optional here for the same reason they are absent
 * there: a rename has no device and no size, a fresh account has no last
 * change. Typing them as `number` and rendering a zero would put "1 Jan
 * 1970" and "0 bytes" on the page as though they were facts.
 */

export type Timestamp = number // seconds since the Unix epoch, UTC

export interface TokenPair {
  access_token: string
  refresh_token: string
  token_type: string
  expires_at: Timestamp
  refresh_expires_at: Timestamp
  user_id: string
  device_id: string
}

export interface Overview {
  sync_roots: number
  devices: number
  revoked_devices: number
  files: number
  directories: number
  deleted_files: number
  versions: number
  stored_bytes: number
  logical_bytes: number
  deduplicated_bytes: number
  open_errors: number
  last_change_at?: Timestamp
}

export interface SyncRoot {
  id: string
  name: string
  event_counter: number
  created_at: Timestamp
}

export interface Device {
  id: string
  device_name: string
  platform: 'windows' | 'linux' | 'macos'
  created_at: Timestamp
  revoked: boolean
  /** True for the device this session is signed in as. */
  current: boolean
  last_seen_at?: Timestamp
  revoked_at?: Timestamp
}

export type EntryType = 'file' | 'directory'

export interface FileRecord {
  id: string
  sync_root_id: string
  relative_path: string
  entry_type: EntryType
  path_generation: number
  is_deleted: boolean
  current_version_id?: string
}

export interface FileVersion {
  id: string
  file_id: string
  version_number: number
  content_hash: string
  size_bytes: number
  created_at: Timestamp
  created_by_device_id?: string
  base_version_id?: string
}

export type ChangeEventType = 'create' | 'update' | 'delete' | 'rename'

export interface ActivityEntry {
  sync_root_id: string
  sync_root_name: string
  event_seq: number
  file_id: string
  event_type: ChangeEventType
  path: string
  created_at: Timestamp
  version_id?: string
  old_path?: string
  device_id?: string
  device_name?: string
  size_bytes?: number
  content_hash?: string
}

/**
 * The server's paging cursor, returned verbatim on the next request. Its
 * parts are the server's business; treat it as opaque.
 */
export interface ActivityCursor {
  before_at: number
  before_root: string
  before_seq: number
}

export interface ActivityPage {
  activity: ActivityEntry[]
  has_more: boolean
  sync_root_id?: string
  next?: ActivityCursor
}

export type SyncOperation = 'upload' | 'download' | 'delete' | 'rename' | 'scan' | 'pull'

export type SyncErrorKind =
  | 'configuration'
  | 'unauthorized'
  | 'transport'
  | 'protocol'
  | 'local_io'
  | 'state_store'
  | 'conflict'

export interface SyncError {
  id: string
  operation: SyncOperation
  kind: SyncErrorKind
  message: string
  attempts: number
  first_seen_at: Timestamp
  last_seen_at: Timestamp
  resolved: boolean
  device_id?: string
  sync_root_id?: string
  relative_path?: string
  resolved_at?: Timestamp
}

export interface RestoreResult {
  file: FileRecord
  version: FileVersion
  event_seq: number
}
