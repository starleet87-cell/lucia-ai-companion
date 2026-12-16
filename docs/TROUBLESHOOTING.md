# Troubleshooting

Start with `lucia doctor`. The bridge's log is `user/bridge.log` in Lucia's folder.

## The page says "game link idle"
- Is GTA VI running, in gameplay (not the title screen), with Lucia loaded? Press **Load Lucia into the game**.
- Is the PS5Upload app open and connected to the console? `lucia doctor` checks it.
- While the pause menu or map is open the state stops changing; that's normal.

## "Load Lucia" fails
- *"GTA VI isn't the app in front"*: the game must be the running, focused app and in gameplay. Only title
  PPSA38500 version 01.002.001 is supported.
- *"Lucia is already loaded in this game session"*: that's the crash guard. Close and restart the game first.
- *"couldn't reach the PS5 loader"*: the ELF loader payload (port 9021) isn't running. Start your payloads again.
- *"Step 1 reported a problem"*: restart the game before trying again, and check Kstuff is running for your
  firmware.

## She doesn't talk out loud
- No ElevenLabs key: she shows text only. Add one with `lucia setup`.
- `tv voice: ElevenLabs failed ... HTTP 401` in the log: the key is wrong or lacks Text to Speech access.
- `... voice not found`: add the "Lina" voice to your ElevenLabs voices, or set another `ELEVENLABS_VOICE_ID`.
- Out of characters on your ElevenLabs plan: she falls back to text.

## The controller mic does nothing
- It needs ElevenLabs (Speech to Text access on the key).
- Press mute, speak, press mute again. The log shows `controller mic: heard '...'`.
- The mic is armed a few seconds after loading (`controller mic armed` in the log).

## Replies are slow or fail
- `LLM error` in the log: the AI isn't signed in or the key is wrong. `lucia doctor`, then `lucia setup`.
- Keep `LUCIA_EFFORT=low`. Web searches take 10-15 s.
- If the computer sleeps or runs on a weak connection, everything slows down; keep it awake and near the router.

## The game froze or crashed
- Restart the game, then load Lucia once. Never load twice into one game session.
- If it happens repeatedly at the same moment, open an issue with the last 50 lines of `user/bridge.log`.

## No places / "map data missing"
`lucia update` downloads the map data again (it comes from the original projects; if one of them is down, try
later).
