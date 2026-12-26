<h3>Audio / Video</h3>
<p>Choose how FPP handles sound and video. The <b>Media Backend</b> toggle at the top selects Simple (recommended) or Advanced Full PipeWire.</p>

<h4>A/V Mode</h4>
<ul>
    <li><b>Media Backend</b> (dropdown) — <b>Simple</b> = one audio card + one display, FPP configures it automatically. <b>Advanced (Full PipeWire)</b> = unlocks Output Groups, Input Mixing, Routing Matrix, Video Groups, AES67 and Opus RTP. Requires reboot when changed. All PipeWire options below appear only in Advanced; Simple uses the <i>Simple Audio / Simple Video</i> sections instead.</li>
</ul>

<h4>General Audio</h4>
<ul>
    <li><b>WLED Sound Reactive Source</b> (dropdown) — Source for WLED Sound-Reactive effects. Can be the currently playing media or a live audio input.</li>
    <li><b>WLED Audio Sync</b> (dropdown) — How to sync WLED audio data over the network via UDP 11988. <b>Off</b> = no sync. <b>Send</b> = broadcast FPP’s FFT/volume to external WLED nodes. <b>Receive</b> = use a remote microphone instead of local audio.</li>
    <li><b>WLED Audio Sync Address</b> (text) — Multicast/unicast/broadcast address for WLED sync. Default <code>239.0.0.1</code> (WLED multicast group). Use a specific IP or broadcast on networks that filter multicast.</li>
    <li><b>WLED Audio Sync Port</b> (number) — UDP port for WLED sync. Default 11988. Change only if you changed it on your other WLED devices. <i>Advanced level.</i></li>
    <li><b>Disable IP announcement</b> (checkbox) — When unchecked, FPP speaks the current IP addresses over the audio output at boot. Check to silence this for shows that use a transmitter or speakers.</li>
    <li><b>Disable Volume Slider</b> (checkbox) — Hides the volume slider on the Status page to prevent accidental changes.</li>
    <li><b>FPP Audio Mixer</b> (checkbox, Mac and Windows) — New, and off by default. FPP mixes the sound itself and sends it straight to the computer’s audio output. Songs follow each other without a gap, and the lights stay closer to what is heard. FPP’s volume no longer changes the computer’s own volume, so set that one to a suitable level first. If the audio output is unplugged, the show carries on: the sound moves to the computer’s default output, or comes back when an output is available. <i>Requires FPPD restart.</i></li>
    <li><b>Audio Output Groups</b> (button, Mac and Windows) — Shown once the <b>FPP Audio Mixer</b> is on. Plays the show on several sound cards at once, for example speakers and an FM transmitter. Every enabled group plays everything unless <b>Input Mixing</b> says otherwise, and each card in it has its own volume, delay, EQ and left/right mapping. FPP keeps the cards in step with each other, so <b>Delay</b> is only for what comes after the card, such as speakers further away or a wireless link; <b>Sync Calibration</b> plays a click to set it by ear. Changes take effect without a restart. With no enabled group, FPP plays on the <b>Audio Output Device</b>. The mixer button beside the volume slider on the Status page then shows each group and card, with its level.</li>
    <li><b>Input Mixing</b> (button, Mac and Windows) — Shown once the <b>FPP Audio Mixer</b> is on. Groups FPP’s five media streams into input groups, each with its own volume and EQ, and sends each group to the <b>Audio Output Groups</b> you tick. For example, music can go to every output and announcements only to the speakers. A stream that is in no input group goes where stream 1 goes. With no input groups, every output group plays everything. An input group can also have a <b>Microphone / Line In</b>, or an <b>Opus RTP</b> or <b>VBAN</b> stream from the network; these only play where an input group sends them, and they play whether or not the show does. They are heard a fraction of a second late, and a microphone near the speakers it plays on can howl. macOS asks once whether FPP may use the microphone; on Windows the switch is in the privacy settings.</li>
    <li><b>Routing Matrix</b> (button, Mac and Windows) — Shown once the <b>FPP Audio Mixer</b> is on. A grid of input groups and output groups, with a volume and mute for each connection, the input groups’ EQ, and presets. Loading a preset fades to its routing at once, also while a song plays; the <b>Pipewire Apply Routing Preset</b> command does the same from a playlist or the schedule.</li>
    <li><b>Opus RTP Audio Streaming</b> (button, Mac and Windows) — Shown once the <b>FPP Audio Mixer</b> is on. Compressed audio to and from other FPPs, good for WiFi. Add a stream it sends to an <b>Audio Output Group</b>, like a sound card; add one it receives to an input group on the <b>Input Mixing</b> page.</li>
    <li><b>VBAN Audio Streaming</b> (button, Mac and Windows) — The same with uncompressed audio, which Voicemeeter and the VB-Audio tools also speak.</li>
    <li><b>Keep Audio Output Open</b> (checkbox) — Keeps the audio output running all the time, so media that starts without warning (sound effects from GPIO inputs, commands or the API) plays without the start-up delay — up to most of a second on a BeagleBone or with some USB sound cards. Scheduled playlists and back-to-back media already avoid that delay, so most shows do not need this. Uses a little CPU continuously. Takes effect immediately. On a Mac or a Windows computer it needs the <b>FPP Audio Mixer</b>, and is shown once that is on. <i>Advanced level.</i></li>
    <li><b>Global Audio/Sequence Offset</b> (number, ms, -9999 to 9999) — Shifts audio vs. sequence on every device via MultiSync. Positive moves audio ahead. Affects all files; for per-file fixes, edit the audio/sequence instead. <i>Requires FPPD restart.</i></li>
    <li><b>Configure Sound Card Aliases</b> (button / modal) — Give cards friendly names like “Transmitter” or “Amplifier” shown in all audio dropdowns. Works for both ALSA and PipeWire.</li>
</ul>

<h4>Simple Audio (shown when Media Backend = Simple)</h4>
<ul>
    <li><b>Audio Output Device</b> (dropdown) — Which sound card plays audio. Stored by the card’s stable ALSA ID so adding/removing a USB device does not lose the selection. If empty, FPP picks the first available card. <i>Requires reboot to apply.</i> On macOS and Windows it lists the computer’s own outputs by name, and a change applies from the next track, or at once with the <b>FPP Audio Mixer</b> on; <b>--System Default--</b> follows the computer’s choice, and also plays while the chosen device is not connected.</li>
    <li><b>Audio Sample Rate</b> (dropdown) — Rate the PipeWire graph runs at. <b>Default</b> = 44100 unless the card clocks elsewhere. Options: Default, 44100, 48000, 96000. In Advanced, per-card rates are set in Audio Output Groups.</li>
    <li><b>Audio Period Size</b> (dropdown) — Buffer size handed to the card (graph quantum). Smaller = lower latency; larger = more stable on a busy player. Options: 1024,1536,2048,2560,3072,3584,4096,5120,6144,7168,8192. In Advanced, per-card in Output Groups.</li>
</ul>

<h4>General PipeWire (Advanced only)</h4>
<ul>
    <li><b>Suspend Audio Device When Idle</b> (checkbox) — Lets PipeWire suspend the card when nothing plays. Saves ~4–5% CPU on single-core boards when idle. Turn off only if a card fails to wake correctly.</li>
    <li><b>AES67 Sets the Audio Clock Rate</b> (checkbox) — Run the audio graph at 48 kHz, the rate AES67 uses, even when a sound card shares an output group with an AES67 send. The card then converts to its own clock rate, which adds a little CPU and latency on the card path but lets the AES67 stream run much cheaper. Matters most on a cape whose card is fixed at 88.2 kHz. Leave it off to keep the card's clock and the best local sound. Takes effect the next time the Output Audio Groups are applied.</li>
    <li><b>Configure Routing Matrix</b> (button) — Grid of input-group → output-group connections with per-path volume, mute, effects and presets.</li>
    <li><b>Visualise Current Pipeline</b> (link) — Opens <code>pipewire-graph.php</code>, a live graph of sources, sinks and processing nodes for troubleshooting.</li>
</ul>

<h4>PipeWire Audio (Advanced only)</h4>
<ul>
    <li><b>Configure Input Mixing (Mix Buses)</b> (button) — Mix multiple sources (FPP streams, ALSA line-in, AES67, Opus RTP and VBAN receives) into input groups before routing.</li>
    <li><b>Configure Output Audio Groups</b> (button) — Combine multiple sound cards into virtual sinks with per-card volume/EQ/channel mapping. When every enabled group contains only AES67 sends and no sound card, the audio graph runs at 48 kHz instead of the card's clock, which is a good deal cheaper on a cape whose fixed clock is 88.2 kHz; adding a card to a group puts the card's clock back. Applying the groups restarts PipeWire.</li>
</ul>

<h4>PipeWire Audio Network Streams (Advanced only)</h4>
<ul>
    <li><b>Configure AES67 Instances</b> (button) — Pro-audio over IP; each instance becomes a virtual sound card on the network.</li>
    <li><b>Configure Opus RTP Instances</b> (button) — Compressed audio over WiFi/wired using Opus codec — good for wireless or where AES67 is costly.</li>
    <li><b>Configure VBAN Streams</b> (button) — Uncompressed audio to and from Voicemeeter and the VB-Audio tools. A received stream becomes a PipeWire source you can use in Input Mixing or as the WLED Sound Reactive Source; a sent stream becomes a sink an Output Group can feed. Applying a change restarts PipeWire.</li>
</ul>

<h4>PipeWire Video (Advanced only)</h4>
<ul>
    <li><b>Configure Video Input Sources</b> (button) — Persistent sources (test patterns, cameras) visible in the graph.</li>
    <li><b>Configure Video Output Groups</b> (button) — Each group fans one video signal to many destinations (HDMI, overlays, network).</li>
    <li><b>Configure RTSP Outputs</b> (button) — Serves video+audio as an RTSP URL on every interface, no SDP copy needed.</li>
</ul>

<h4>Simple Video (shown when Media Backend = Simple)</h4>
<ul>
    <li><b>Default Video Output Device</b> (dropdown) — Where playlist videos play: a Pixel Overlay model on any platform, or HDMI/composite on Raspberry Pi.</li>
    <li><b>Hardware Decoding</b> (checkbox) — Use the hardware decoder for video. On is faster; off uses more CPU but can give finer control.</li>
    <li><b>Local Media/Sequence Offset</b> (number, ms) — Shifts media vs. sequence on this device only. Positive moves media ahead. For per-file fixes, edit the file instead. <i>Requires restart.</i></li>
    <li><b>Ignore Media Sync Packets</b> (checkbox, Remote only) — Remote starts/stops video with the Player but does not chase sync during playback. Smoother but may drift.</li>
</ul>

<h4>Video window (Mac and Windows)</h4>
<p>On a Mac or a Windows computer, videos whose <b>Video Out</b> is the default play in a window named <b>FPP Video Output</b>. It opens when a video starts, closes shortly after the last one ends, and opens again where you left it, so it can be put on a projector once and stay there. On Windows, double-click it or press <b>F11</b> for full screen, and again (or <b>Esc</b>) to go back; FPP remembers that too. On a Mac, use the green button. The display does not go to sleep while a video is playing.</p>

<h4>HDMI Display (Raspberry Pi and BeagleBone, both modes)</h4>
<ul>
    <li><b>Force HDMI Display</b> (checkbox, Raspberry Pi) — Force HDMI as default display. Needed if HDMI is not detected at boot or was dark when the Pi started. When on, composite output is unavailable until disabled. <i>Reboot required.</i></li>
    <li><b>Enable HDMI Display</b> (checkbox, BeagleBone Black variants) — Enables the BeagleBone HDMI port. <b>Warning:</b> when enabled, many GPIO pins used by capes are disabled.</li>
    <li><b>Force HDMI Resolution</b> (dropdown) — Lock HDMI to a specific resolution. Default = whatever the display reports as its preferred mode at boot. Useful when a display or projector picks a mode that doesn’t suit it, such as one whose shape doesn’t match the screen size it reports. On a BeagleBone it shows once <b>Enable HDMI Display</b> is on. <i>Reboot required.</i></li>
    <li><b>Force HDMI Mode Timing</b> (dropdown) — How the timings of a forced resolution are made when the display does not list that mode itself, as LED wall senders often don’t above 60 Hz. <b>Auto</b> uses the display’s own timings when it lists the mode, and otherwise the kernel’s (GTF). <b>Standard VESA (CVT)</b> uses computed VESA timings: try it first when a forced mode gives no picture. <b>CVT Reduced Blanking</b> uses shorter blanking and a lower pixel clock, for a high refresh rate at a large resolution; some displays refuse it. A mode the display does list always uses its own timings. No effect when Force HDMI Resolution is Default, or for a resolution saved with its own timing letter (such as <code>1024x768M@80</code>). Shown under Force HDMI Resolution at the Advanced UI level. <i>Reboot required.</i></li>
    <li><b>Force Port 2 HDMI Resolution</b> (dropdown, Pi 4 / Pi 5) — Same for the second HDMI port. <i>Reboot required.</i></li>
    <li><b>Force Port 2 HDMI Mode Timing</b> (dropdown, Pi 4 / Pi 5) — Same as Force HDMI Mode Timing, for the second HDMI port. Shown under Force Port 2 HDMI Resolution at the Advanced UI level. <i>Reboot required.</i></li>
</ul>
<p>The resolution lists are sorted by size and then refresh rate. Each board lists the modes its HDMI output can drive: a Pi 4 or Pi 5 up to 4096x2160 and 1920x1080 at 120 Hz, a Pi 0–3 up to 1600x1200 and 1920x1080 at 50 Hz, and a BeagleBone Black up to 1280x1024 at 60 Hz and 1920x1080 at 30 Hz. A resolution saved through the API that is not in the list is still shown, at the end, so loading this page does not change it.</p>
<p><b>Choosing a refresh rate for an LED wall sender.</b> A show plays at its sequence’s frame rate, and the display shows each frame for a whole number of refreshes. When the refresh rate is a whole multiple of the frame rate, every frame gets the same number of refreshes and movement is even. Otherwise frames alternate between longer and shorter, which shows up as judder on scrolling text. FPP’s frame timing is not locked to the display, so expect an occasional uneven frame even then.</p>
<table class="table table-sm w-auto">
    <thead><tr><th>Show frame rate</th><th>Even refresh rates</th></tr></thead>
    <tbody>
        <tr><td>20 fps (50 ms)</td><td>60, 80, 100, 120 Hz</td></tr>
        <tr><td>25 fps (40 ms)</td><td>50, 75, 100 Hz</td></tr>
        <tr><td>30 fps</td><td>60, 120 Hz</td></tr>
        <tr><td>40 fps (25 ms)</td><td>80, 120 Hz</td></tr>
        <tr><td>50 fps (20 ms)</td><td>50, 100 Hz</td></tr>
    </tbody>
</table>
<p>Check that the sender accepts the mode, and set Force HDMI Mode Timing (Advanced level) if it gives no picture.</p>
