/**
 * The one place that talks to the server.
 *
 * Two things live here rather than in the components that need them:
 * sending the bearer token, and recovering from an expired one. An access
 * token lasts minutes, so a dashboard left open on a desk will meet an
 * expiry on almost every visit. Handling that in each page would mean
 * getting it right in each page.
 */

import type {
  ActivityCursor,
  ActivityPage,
  Device,
  FileRecord,
  FileVersion,
  Overview,
  RestoreResult,
  SyncError,
  SyncOperation,
  SyncRoot,
  TokenPair,
} from './types'

/** A failure with the status, so a page can tell "expired" from "broken". */
export class ApiError extends Error {
  readonly status: number
  readonly code: string
  readonly requestId: string | null

  constructor(status: number, code: string, message: string, requestId: string | null) {
    super(message)
    this.name = 'ApiError'
    this.status = status
    this.code = code
    this.requestId = requestId
  }

  /** True when signing in again is the fix. */
  get isUnauthorized(): boolean {
    return this.status === 401
  }
}

/**
 * Where the tokens live between calls.
 *
 * The access token is held in memory only: it is short-lived, and keeping
 * it out of storage means a reload cannot hand it to anything. The refresh
 * token does go to localStorage, which is a deliberate trade -- without it
 * every reload would be a login -- and is why the server rotates it and
 * burns the whole chain if a used one comes back (ADR-008).
 */
const REFRESH_KEY = 'syncbox.refresh_token'

let accessToken: string | null = null
let onSignedOut: (() => void) | null = null

export function setAccessToken(token: string | null): void {
  accessToken = token
}

export function getRefreshToken(): string | null {
  return localStorage.getItem(REFRESH_KEY)
}

export function setRefreshToken(token: string | null): void {
  if (token === null) localStorage.removeItem(REFRESH_KEY)
  else localStorage.setItem(REFRESH_KEY, token)
}

/** Called when the session cannot be recovered and the user must sign in. */
export function setSignedOutHandler(handler: (() => void) | null): void {
  onSignedOut = handler
}

export function storeTokens(pair: TokenPair): void {
  setAccessToken(pair.access_token)
  setRefreshToken(pair.refresh_token)
}

export function clearTokens(): void {
  setAccessToken(null)
  setRefreshToken(null)
}

async function toError(response: Response): Promise<ApiError> {
  const requestId = response.headers.get('X-Request-Id')
  try {
    const body = await response.json()
    const problem = body?.error ?? {}
    return new ApiError(
      response.status,
      problem.code ?? 'error',
      problem.message ?? response.statusText,
      requestId,
    )
  } catch {
    // A failure with no JSON body at all: a proxy error, or the server
    // being down. Saying so beats reporting "unexpected end of input".
    return new ApiError(response.status, 'error', response.statusText || 'request failed', requestId)
  }
}

/**
 * Exchanges the refresh token for a new pair.
 *
 * Shared, not per-call: several requests can hit a 401 at the same moment,
 * and each refreshing separately would rotate the token several times. The
 * server treats a reused refresh token as a leak and revokes the device, so
 * that race would sign the user out rather than keep them in.
 */
let refreshInFlight: Promise<boolean> | null = null

async function refreshAccess(): Promise<boolean> {
  if (refreshInFlight) return refreshInFlight

  refreshInFlight = (async () => {
    const refresh = getRefreshToken()
    if (!refresh) return false
    try {
      const response = await fetch('/api/v1/auth/refresh', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ refresh_token: refresh }),
      })
      if (!response.ok) {
        clearTokens()
        return false
      }
      storeTokens((await response.json()) as TokenPair)
      return true
    } catch {
      return false
    } finally {
      refreshInFlight = null
    }
  })()

  return refreshInFlight
}

interface RequestOptions {
  method?: string
  body?: unknown
  /** Set on a retry, so one failed refresh cannot loop. */
  retrying?: boolean
  /** Login and register have no token yet and must not trigger a refresh. */
  anonymous?: boolean
}

async function request<T>(path: string, options: RequestOptions = {}): Promise<T> {
  const headers: Record<string, string> = {}
  if (options.body !== undefined) headers['Content-Type'] = 'application/json'
  if (accessToken && !options.anonymous) headers['Authorization'] = `Bearer ${accessToken}`

  const response = await fetch(`/api${path}`, {
    method: options.method ?? 'GET',
    headers,
    body: options.body === undefined ? undefined : JSON.stringify(options.body),
  })

  if (response.status === 401 && !options.anonymous && !options.retrying) {
    if (await refreshAccess()) {
      return request<T>(path, { ...options, retrying: true })
    }
    clearTokens()
    onSignedOut?.()
  }

  if (!response.ok) throw await toError(response)
  if (response.status === 204) return undefined as T
  return (await response.json()) as T
}

// --- authentication ---------------------------------------------------------

/**
 * The dashboard registers itself as a device, because the server has no
 * other notion of a caller: a token belongs to a device. It claims the
 * platform the browser is running on, so the devices page does not show a
 * row that contradicts where the user is sitting.
 */
function browserPlatform(): Device['platform'] {
  const agent = navigator.userAgent
  if (agent.includes('Mac')) return 'macos'
  if (agent.includes('Linux') || agent.includes('Android')) return 'linux'
  return 'windows'
}

function deviceName(): string {
  return 'dashboard'
}

export const api = {
  async register(email: string, password: string): Promise<TokenPair> {
    const pair = await request<TokenPair>('/v1/auth/register', {
      method: 'POST',
      anonymous: true,
      body: { email, password, device_name: deviceName(), platform: browserPlatform() },
    })
    storeTokens(pair)
    return pair
  },

  async login(email: string, password: string): Promise<TokenPair> {
    const pair = await request<TokenPair>('/v1/auth/login', {
      method: 'POST',
      anonymous: true,
      body: { email, password, device_name: deviceName(), platform: browserPlatform() },
    })
    storeTokens(pair)
    return pair
  },

  /** Restores a session from the stored refresh token, if there is one. */
  async resume(): Promise<boolean> {
    return refreshAccess()
  },

  async logout(): Promise<void> {
    const refresh = getRefreshToken()
    clearTokens()
    if (!refresh) return
    try {
      // Best effort. The tokens are already gone locally, so a server that
      // cannot be reached must not keep the user staring at a sign-out
      // that never finishes.
      await request('/v1/auth/logout', {
        method: 'POST',
        anonymous: true,
        body: { refresh_token: refresh },
      })
    } catch {
      /* already signed out locally */
    }
  },

  // --- the dashboard's own endpoints ----------------------------------------

  overview(): Promise<Overview> {
    return request<Overview>('/v1/overview')
  },

  syncRoots(): Promise<{ sync_roots: SyncRoot[] }> {
    return request<{ sync_roots: SyncRoot[] }>('/v1/sync-roots')
  },

  devices(includeRevoked = false): Promise<{ devices: Device[] }> {
    return request<{ devices: Device[] }>(`/v1/devices?include_revoked=${includeRevoked}`)
  },

  revokeDevice(id: string): Promise<unknown> {
    return request(`/v1/devices/${id}`, { method: 'DELETE' })
  },

  files(syncRootId: string): Promise<{ files: FileRecord[] }> {
    return request<{ files: FileRecord[] }>(`/v1/files?sync_root_id=${encodeURIComponent(syncRootId)}`)
  },

  file(id: string): Promise<FileRecord> {
    return request<FileRecord>(`/v1/files/${id}`)
  },

  versions(fileId: string): Promise<{ versions: FileVersion[] }> {
    return request<{ versions: FileVersion[] }>(`/v1/files/${fileId}/versions`)
  },

  restore(fileId: string, versionId: string): Promise<RestoreResult> {
    return request<RestoreResult>(`/v1/files/${fileId}/restore`, {
      method: 'POST',
      body: { version_id: versionId },
    })
  },

  deleteFile(fileId: string): Promise<unknown> {
    return request(`/v1/files/${fileId}`, { method: 'DELETE' })
  },

  activity(options: { syncRootId?: string; limit?: number; cursor?: ActivityCursor } = {}): Promise<ActivityPage> {
    const query = new URLSearchParams()
    if (options.syncRootId) query.set('sync_root_id', options.syncRootId)
    if (options.limit) query.set('limit', String(options.limit))
    if (options.cursor) {
      query.set('before_at', String(options.cursor.before_at))
      query.set('before_root', options.cursor.before_root)
      query.set('before_seq', String(options.cursor.before_seq))
    }
    const suffix = query.toString()
    return request<ActivityPage>(`/v1/activity${suffix ? `?${suffix}` : ''}`)
  },

  errors(includeResolved = false): Promise<{ errors: SyncError[] }> {
    return request<{ errors: SyncError[] }>(`/v1/errors?include_resolved=${includeResolved}`)
  },

  resolveError(id: string): Promise<SyncError> {
    return request<SyncError>(`/v1/errors/${id}`, { method: 'DELETE' })
  },

  resolveAllErrors(): Promise<{ resolved: number }> {
    return request<{ resolved: number }>('/v1/errors', { method: 'DELETE' })
  },

  reportError(report: {
    operation: SyncOperation
    kind: SyncError['kind']
    message: string
    sync_root_id?: string
    relative_path?: string
  }): Promise<SyncError> {
    return request<SyncError>('/v1/errors', { method: 'POST', body: report })
  },
}
