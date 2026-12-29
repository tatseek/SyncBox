import { defineConfig } from 'vite'
import react from '@vitejs/plugin-react'
import tailwindcss from '@tailwindcss/vite'

// The dev server proxies /api to the C++ server, so the browser sees one
// origin and no CORS is involved in the common case. The server's
// --allow-origin flag exists for the other case: pointing this app at a
// server somewhere else, where the proxy cannot help.
export default defineConfig({
  plugins: [react(), tailwindcss()],
  server: {
    port: 5173,
    proxy: {
      '/api': {
        target: process.env.SYNCBOX_API ?? 'http://127.0.0.1:8080',
        changeOrigin: false,
      },
    },
  },
})
