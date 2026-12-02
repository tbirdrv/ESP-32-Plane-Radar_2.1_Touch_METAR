# OpenSky Proxy Server for ESP32 Plane Radar

A local HTTP proxy that bridges the ESP32 radar device to the OpenSky Network API, providing unlimited ADS-B state vectors and efficient flight d/d lookups.

## Why This?

- **Free unlimited receiver data**: Your own receiver's `/states/own` has NO rate limits or credit cost
- **Smarter d/d lookups**: 4000 credits/day = ~1000 flight lookups (vs 30-minute delays with direct API)
- **Local HTTP**: No TLS on ESP32, faster responses, smaller binary
- **Central caching**: Flight d/d data cached on your feeder PC, shared with all clients

## Quick Start

### 1. Prerequisites

```bash
pip install flask opensky-api
```

### 2. OpenSky Credentials

You have two options:

Set your OpenSky API client credentials as environment variables before starting
the proxy. Do not commit credentials to the repository.

**PowerShell**
```powershell
$env:OPENSKY_CLIENT_ID = "your-client-id"
$env:OPENSKY_CLIENT_SECRET = "your-client-secret"
```

**macOS/Linux**
```bash
export OPENSKY_CLIENT_ID="your-client-id"
export OPENSKY_CLIENT_SECRET="your-client-secret"
```

### 3. Run the Server

```bash
cd scripts
python opensky_proxy.py
```

The server starts on `0.0.0.0:5000` with these endpoints:

- **`GET /api/states`** → Returns all aircraft from your receiver (replaces adsb.fi)
- **`GET /api/flights/<icao24>`** → Returns `{dep, dest, quality}` for a single aircraft
- **`GET /api/stats`** → Cache stats and system info
- **`GET /health`** → Health check

### 4. Configure ESP32

The ESP32 code is hardcoded to query `http://192.168.1.100:5000/api`. Update if your feeder PC has a different IP:

```cpp
// In src/services/adsb_client.cpp, line ~24:
constexpr char kProxyBase[] = "http://YOUR_IP:5000/api";
```

## Performance

### API Credit Budget

- **4000 credits/day** (Standard user, or 8000 as active feeder)
- **4 credits per flight lookup** (via `/flights/aircraft` endpoint)
- **= 1000 lookups/day max** (~1 per 86 seconds)

### Caching Strategy

- **Flight cache TTL**: 60 minutes (configurable in `opensky_proxy.py`)
- **LRU eviction**: When cache reaches 500 entries, oldest is dropped
- **Persistence**: Cache saved to disk every 30 seconds

### Data Flow

```
ESP32 (every ~10s)
  ├─> GET /api/states
  │   └─> Python queries /states/own (unlimited, FREE)
  │       └─> Returns filtered JSON
  └─> GET /api/flights/<icao24> (on NEW callsigns only)
      └─> Python queries /flights/aircraft (4 credits)
          └─> Caches result for 1 hour
```

## Troubleshooting

### ESP32 can't reach proxy

- Check firewall (port 5000)
- Verify IP address in `kProxyBase`
- Test: `curl http://192.168.1.100:5000/health`

### "No states received" error

- OpenSky feeder may be offline
- Check https://opensky-network.org/my-opensky/receivers
- Restart the proxy server

### "API ERROR" in logs

- Check OpenSky credentials in `credentials.json`
- Verify 4000+ credits available at https://opensky-network.org/my-opensky/account
- Wait 1 hour if daily quota exhausted

### Cache file not saving

- Check permissions on `scripts/` directory
- Ensure `flight_cache.json` is writable

## Endpoints Reference

### GET /api/states
Returns current ADS-B state vectors from own receiver.

**Response:**
```json
{
  "ac": [
    {
      "hex": "3C4B26",
      "callsign": "D-ABYF",
      "lat": 50.1234,
      "lon": 8.5678,
      "alt": 12500,
      "gs": 450.2,
      "track": 180.5,
      "ts": 1688123456
    }
  ],
  "now": 1688123456,
  "source": "opensky-own-receiver"
}
```

### GET /api/flights/<icao24>
Lookup d/d airports for an aircraft by ICAO24 address.

**Example:** `GET /api/flights/3c4b26`

**Response:**
```json
{
  "dep": "EDDF",
  "dest": "EGLL",
  "quality": "confirmed",
  "timestamp": 1688123456,
  "callsign": "D-ABYF  "
}
```

**Error Response (404):**
```json
{
  "error": "Flight not found",
  "icao24": "3c4b26"
}
```

### GET /api/stats
Returns cache statistics and system info.

**Response:**
```json
{
  "cache_size": 156,
  "last_states_count": 47,
  "cache_file": "/path/to/flight_cache.json",
  "timestamp": "2024-07-07T14:23:45.123456"
}
```

### GET /health
Simple health check.

**Response:**
```json
{
  "status": "ok",
  "receiver_connected": true
}
```

## Logs

The server prints extensive logs to stdout:

```
[INIT] Started background state polling thread
[INIT] Starting Flask web server on 0.0.0.0:5000
[STATES] Polled 47 aircraft from own receiver at 2024-07-07T14:23:45.123456
[CACHE HIT] 3c4b26 -> EDDF/EGLL
[API] Querying 3e1bf9 for flights in last 2 hours...
[API] 3e1bf9 (DAISY12): LFPG -> LEMD
[CACHE] Saved 156 flights to flight_cache.json
```

## Advanced Config

Edit `opensky_proxy.py` constants to customize:

```python
CACHE_FILE = Path(...) / "flight_cache.json"  # Where to persist cache
CACHE_TTL_MINUTES = 60                     # Flight data expiry
API_POLL_INTERVAL_SECONDS = 10             # How often to fetch states
```

## License

Same as ESP32-Plane-Radar project.
