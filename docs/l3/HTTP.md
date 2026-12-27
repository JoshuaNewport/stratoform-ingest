# Admin API Guide (HTML/API Endpoints)

The `stratoform-l3` daemon provides a RESTful Admin API by default. It can be disabled by starting the service with the `--no-http` flag. It listens on **127.0.0.1:13481** by default; use `--port N` and `--admin-bind ADDR` to change that.

### Base URL: `http://127.0.0.1:13481/api/`

Every `POST` must send `Content-Type: application/json` (also for
`/api/pause` and `/api/resume`, with a body such as `{}`); other content types
get `415`. Requests from web pages are refused (`403`) unless their origin is
listed in `SC_ADMIN_CORS_ORIGINS`, see
[PORTS_AND_ENV.md](../PORTS_AND_ENV.md#all-daemons). Example:

```bash
curl -X POST -H 'Content-Type: application/json' -d '{}' http://127.0.0.1:13481/api/pause
```

---

### Station Management

#### `GET /api/stations`
- **Description**: Returns the list of currently monitored stations.
- **Response**: `[{"name": "KTLX", "status": "active"}, ...]`

#### `POST /api/stations`
- **Description**: Add a new NEXRAD station to the monitored list.
- **Body**: `{"name": "KTLX"}`
- **Response**: `{"success": true, "station": "KTLX"}`

#### `DELETE /api/stations/:name`
- **Description**: Stop monitoring a specific station.
- **Response**: `{"success": true, "station": "KTLX"}`

---

### System Monitoring

#### `GET /api/metrics`
- **Description**: Retrieve overall system performance metrics.
- **Response**:
```json
{
    "avg_frames_per_minute": 1.25,
    "disk_usage_gb": 4.52,
    "disk_usage_mb": 4628,
    "frame_count": 125,
    "fetch_retries_exhausted": 0,
    "fetch_retries_pending": 1,
    "fetch_retries_total": 3,
    "frames_failed": 2,
    "frames_fetched": 123,
    "last_fetch_timestamp": 1708892143000,
    "success_rate": 98.4,
    "uptime_seconds": 3600
}
```
- `frames_failed` counts every failed attempt. In S3 polling mode a failed
  download is retried up to 4 times (after 15, 30, 60 and 120 s):
  `fetch_retries_pending` are waiting, `fetch_retries_total` have been
  re-queued, and `fetch_retries_exhausted` were given up (those frames are
  missing; each is logged as "Giving up on ..."). SQS mode leaves the message
  unacked instead, so SQS redelivers it.

#### `GET /api/status`
- **Description**: Get current service operational status.
- **Response**: `{"fetcher_running": true, "status": "operational", "timestamp": 1708892143}`

---

### System Configuration

#### `GET /api/config`
- **Description**: Retrieve current memory and performance settings.
- **Response**:
```json
{
    "auto_cleanup_enabled": true,
    "buffer_pool_size": 10,
    "buffer_size_mb": 10,
    "cleanup_interval_seconds": 300,
    "fetcher_thread_pool_size": 4,
    "max_frame_age_hours": 24,
    "max_frames_per_station": 30,
    "scan_interval_seconds": 30
}
```

#### `POST /api/config`
- **Description**: Update system configuration at runtime. Triggers pool re-initialization.
- **Body**: Any subset of the configuration keys.
- **Example Body**: `{"fetcher_thread_pool_size": 8, "buffer_pool_size": 20}`
- **Response**: `{"success": true, "config": { ... updated config ... }}`

---

### Storage Management

#### `POST /api/storage/path`
- **Description**: Not supported. The data directory is fixed for the life of the process; restart with `--data-dir` to change it.
- **Response**: `{"error": "Changing the data directory at runtime is not supported; ...", "path": "/current/data/dir"}`

---

### Process Control

#### `POST /api/pause`
- **Description**: Stop all worker threads and halt data fetching.
- **Response**: `{"success": true, "status": "paused"}`

#### `POST /api/resume`
- **Description**: Restart worker threads and resume data fetching.
- **Response**: `{"success": true, "status": "resumed"}`
