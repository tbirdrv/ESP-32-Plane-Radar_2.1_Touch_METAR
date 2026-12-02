#!/usr/bin/env python3
"""
OpenSky Network proxy server for ESP32 plane radar.
- Polls own receiver states (unlimited, no credit cost)
- Caches flight d/d data from OpenSky API (4000 credits/day budget)
- Serves via HTTP to ESP32
"""

import json
import os
import time
import threading
from datetime import datetime, timedelta
from pathlib import Path
from flask import Flask, jsonify
from opensky_api import OpenSkyApi

# Configuration
CLIENT_ID = os.environ.get("OPENSKY_CLIENT_ID", "").strip()
CLIENT_SECRET = os.environ.get("OPENSKY_CLIENT_SECRET", "").strip()
if not CLIENT_ID or not CLIENT_SECRET:
    raise RuntimeError(
        "Set OPENSKY_CLIENT_ID and OPENSKY_CLIENT_SECRET environment variables"
    )

CACHE_FILE = Path(__file__).parent.parent / "scripts" / "flight_cache.json"
CACHE_TTL_MINUTES = 60  # Keep flight data for 1 hour
API_POLL_INTERVAL_SECONDS = 10  # Poll own states every 10s (matches original cadence)

# Global state
app = Flask(__name__)
api = OpenSkyApi(client_id=CLIENT_ID, client_secret=CLIENT_SECRET)
last_states = None
flight_cache = {}
cache_dirty = False


def load_flight_cache():
    """Load flight cache from disk."""
    global flight_cache
    if CACHE_FILE.exists():
        try:
            with open(CACHE_FILE) as f:
                flight_cache = json.load(f)
            print(f"[CACHE] Loaded {len(flight_cache)} cached flights from {CACHE_FILE}")
        except Exception as e:
            print(f"[CACHE] Error loading cache: {e}")
            flight_cache = {}


def save_flight_cache():
    """Save flight cache to disk."""
    global cache_dirty
    if cache_dirty and flight_cache:
        try:
            with open(CACHE_FILE, 'w') as f:
                json.dump(flight_cache, f, indent=2)
            cache_dirty = False
            print(f"[CACHE] Saved {len(flight_cache)} flights to {CACHE_FILE}")
        except Exception as e:
            print(f"[CACHE] Error saving cache: {e}")


def is_cache_valid(entry):
    """Check if cache entry is still valid (within TTL)."""
    if 'timestamp' not in entry:
        return False
    age_minutes = (time.time() - entry['timestamp']) / 60
    return age_minutes < CACHE_TTL_MINUTES


def lookup_flight(icao24):
    """
    Lookup flight info for an ICAO24 address.
    Returns {dep, dest, quality} or None if not found.
    """
    global flight_cache, cache_dirty
    
    # Check cache first
    if icao24 in flight_cache:
        entry = flight_cache[icao24]
        if is_cache_valid(entry):
            print(f"[CACHE HIT] {icao24} -> {entry['dep']}/{entry['dest']}")
            return entry
        else:
            print(f"[CACHE EXPIRED] {icao24}")
            del flight_cache[icao24]
            cache_dirty = True
    
    # Query OpenSky API
    # Look for flights in the last 2 hours (OpenSky live data)
    now = int(time.time())
    begin = now - (2 * 3600)  # 2 hours ago
    
    try:
        print(f"[API] Querying {icao24} for flights in last 2 hours...")
        flights = api.get_flights_by_aircraft(icao24, begin, now)
        
        if flights:
            # Get most recent flight
            flight = flights[-1] if isinstance(flights, list) else flights
            dep = flight.estDepartureAirport or "UNKNOWN"
            dest = flight.estArrivalAirport or "UNKNOWN"
            
            # Cache it
            flight_cache[icao24] = {
                'dep': dep,
                'dest': dest,
                'quality': 'confirmed',
                'timestamp': time.time(),
                'callsign': flight.callsign
            }
            cache_dirty = True
            print(f"[API] {icao24} ({flight.callsign}): {dep} -> {dest}")
            return flight_cache[icao24]
        else:
            print(f"[API] No flights found for {icao24}")
    except Exception as e:
        print(f"[API ERROR] {icao24}: {e}")
    
    return None


def poll_own_states():
    """
    Poll own receiver states in background.
    This is unlimited, no rate limit, no credit cost.
    """
    global last_states
    
    while True:
        try:
            states = api.get_my_states()
            if states and states.states:
                last_states = states
                count = len(states.states)
                print(f"[STATES] Polled {count} aircraft from own receiver at {datetime.now().isoformat()}")
            else:
                print("[STATES] No states received (receiver may be offline)")
        except Exception as e:
            print(f"[STATES ERROR] {e}")
        
        time.sleep(API_POLL_INTERVAL_SECONDS)


@app.route('/api/states', methods=['GET'])
def get_states():
    """
    Serve current ADS-B states from own receiver.
    Replaces opendata.adsb.fi polling.
    """
    if not last_states or not last_states.states:
        return jsonify({'error': 'No states available'}), 503
    
    # Convert to simple format similar to adsb.fi
    states_list = []
    for sv in last_states.states:
        if sv.callsign and sv.latitude is not None and sv.longitude is not None:
            states_list.append({
                'hex': sv.icao24.upper(),
                'callsign': sv.callsign.strip(),
                'lat': sv.latitude,
                'lon': sv.longitude,
                'alt': sv.baro_altitude if sv.baro_altitude else 0,
                'gs': sv.velocity if sv.velocity else 0,
                'track': sv.true_track if sv.true_track else 0,
                'ts': int(time.time())
            })
    
    return jsonify({
        'ac': states_list,
        'now': int(time.time()),
        'source': 'opensky-own-receiver'
    })


@app.route('/api/flights/<icao24>', methods=['GET'])
def get_flight(icao24):
    """
    Lookup flight info for an ICAO24 address.
    Returns departure/destination airports.
    """
    icao24_lower = icao24.lower()
    result = lookup_flight(icao24_lower)
    
    if result:
        return jsonify(result)
    else:
        return jsonify({'error': 'Flight not found', 'icao24': icao24}), 404


@app.route('/api/stats', methods=['GET'])
def get_stats():
    """Return cache and API statistics."""
    return jsonify({
        'cache_size': len(flight_cache),
        'last_states_count': len(last_states.states) if last_states and last_states.states else 0,
        'cache_file': str(CACHE_FILE),
        'timestamp': datetime.now().isoformat()
    })


@app.route('/health', methods=['GET'])
def health():
    """Health check endpoint."""
    return jsonify({'status': 'ok', 'receiver_connected': last_states is not None})


def main():
    """Start the proxy server."""
    print("="*60)
    print("OpenSky Proxy Server for ESP32 Plane Radar")
    print("="*60)
    print("OpenSky credentials: configured")
    print(f"Cache file: {CACHE_FILE}")
    print(f"Cache TTL: {CACHE_TTL_MINUTES} minutes")
    print(f"Poll interval: {API_POLL_INTERVAL_SECONDS} seconds")
    print()
    
    # Load existing cache
    load_flight_cache()
    
    # Start background polling thread
    poller_thread = threading.Thread(target=poll_own_states, daemon=True)
    poller_thread.start()
    print("[INIT] Started background state polling thread")
    
    # Save cache periodically
    def periodic_save():
        while True:
            time.sleep(30)
            save_flight_cache()
    
    save_thread = threading.Thread(target=periodic_save, daemon=True)
    save_thread.start()
    
    # Start Flask server
    print("[INIT] Starting Flask web server on 0.0.0.0:5000")
    print()
    print("Endpoints:")
    print("  GET /api/states         - Current ADS-B states from own receiver")
    print("  GET /api/flights/<hex>  - Flight info for aircraft (dep/dest)")
    print("  GET /api/stats          - Cache and statistics")
    print("  GET /health             - Health check")
    print()
    
    app.run(host='0.0.0.0', port=5000, debug=False)


if __name__ == '__main__':
    main()
