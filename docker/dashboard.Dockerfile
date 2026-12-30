# syntax=docker/dockerfile:1.7
#
# SyncBox dashboard image: Vite build, served by nginx.
#
# nginx also proxies /api to the server container, so the browser talks to a
# single origin and the CORS allowlist is not involved at all (ADR-018).
#
# Build from the repository root, not from docker/:
#   docker build -f docker/dashboard.Dockerfile -t syncbox-dashboard:dev .

# --- build -------------------------------------------------------------------
FROM node:22-alpine AS build

WORKDIR /app

# The lockfile alone first, so editing a component does not reinstall
# everything. npm ci installs exactly what the lockfile pins.
COPY dashboard/package.json dashboard/package-lock.json ./
RUN npm ci

COPY dashboard/ ./
RUN npm run build

# --- runtime -----------------------------------------------------------------
FROM nginx:1.27-alpine AS runtime

COPY docker/nginx.conf /etc/nginx/conf.d/default.conf
COPY --from=build /app/dist/ /usr/share/nginx/html/

EXPOSE 80

HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=5 \
    CMD wget --quiet --spider http://127.0.0.1/ || exit 1
