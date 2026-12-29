/**
 * Who is signed in, and the three ways that changes: signing in, signing
 * out, and the server refusing a token that cannot be refreshed.
 *
 * The third is why this is a context rather than state in the login page.
 * An expired session is discovered deep inside a data fetch, far from any
 * component that knows what to do about it, so the API client is given a
 * callback that lands here.
 */

import { createContext, useCallback, useContext, useEffect, useMemo, useState } from 'react'
import type { ReactNode } from 'react'

import { api, clearTokens, setSignedOutHandler } from '../api/client'

interface Session {
  userId: string
  deviceId: string
}

interface AuthState {
  session: Session | null
  /** True until the stored refresh token has been tried, so the app does
   *  not flash the login page at someone who is already signed in. */
  resuming: boolean
  signIn: (email: string, password: string) => Promise<void>
  signUp: (email: string, password: string) => Promise<void>
  signOut: () => Promise<void>
}

const AuthContext = createContext<AuthState | null>(null)

export function AuthProvider({ children }: { children: ReactNode }) {
  const [session, setSession] = useState<Session | null>(null)
  const [resuming, setResuming] = useState(true)

  useEffect(() => {
    let cancelled = false

    // The refresh response carries the ids, so resuming needs no extra
    // round trip to learn who this is.
    void (async () => {
      const resumed = await api.resume()
      if (cancelled) return
      if (resumed) {
        try {
          const me = await api.overview()
          // The overview call is the proof the token works. Its contents
          // are not needed here; the pages fetch their own.
          void me
          setSession({ userId: 'self', deviceId: 'self' })
        } catch {
          clearTokens()
        }
      }
      setResuming(false)
    })()

    return () => {
      cancelled = true
    }
  }, [])

  useEffect(() => {
    setSignedOutHandler(() => setSession(null))
    return () => setSignedOutHandler(null)
  }, [])

  const signIn = useCallback(async (email: string, password: string) => {
    const pair = await api.login(email, password)
    setSession({ userId: pair.user_id, deviceId: pair.device_id })
  }, [])

  const signUp = useCallback(async (email: string, password: string) => {
    const pair = await api.register(email, password)
    setSession({ userId: pair.user_id, deviceId: pair.device_id })
  }, [])

  const signOut = useCallback(async () => {
    await api.logout()
    setSession(null)
  }, [])

  const value = useMemo<AuthState>(
    () => ({ session, resuming, signIn, signUp, signOut }),
    [session, resuming, signIn, signUp, signOut],
  )

  return <AuthContext.Provider value={value}>{children}</AuthContext.Provider>
}

export function useAuth(): AuthState {
  const context = useContext(AuthContext)
  if (!context) throw new Error('useAuth must be used inside an AuthProvider')
  return context
}
