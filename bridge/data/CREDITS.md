# Map data credits

Lucia's knowledge of the map comes from three community projects. The installer downloads their data from the
original sources into this folder (it isn't stored in this repository). Each dataset stays under its own license.

- **`gtadb/landmarks_vi.json`**: GTA VI Landmarks Data (CC BY 4.0) — https://map.gtadb.org
  (downloaded from github.com/rolux/gtadb.org, `map/data/6/landmarks.json`). Please don't point Lucia at the live
  gtadb.org site; the project asks for GitHub downloads.
- **`og6/`**: Map data from Open GTA 6 Map (fbritoferreira), CC BY 4.0 — https://github.com/fbritoferreira/gta6
  (`public/data/locations.json`, `categories.json`).
- **`gtavimap/`**: GTAVIMap by jeanropke — https://jeanropke.github.io/GTAVIMap/ (vehicle spawns and the English
  names). The site allows reuse of its data, subject to the game owners' rights. None of its code is used.

`bridge/atlas.py` converts the coordinates to GTA VI world units. Places and notes are written by those
communities, so a spot can be slightly off; Lucia says so when it matters.
