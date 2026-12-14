# Experimental Raspberry Pi preview 0.1

This is a Python/curl/aplay integration prototype, NOT the final C++ engine. It has SSDP and basic SOAP, WAV only, fixed output. No GENA subscriptions, seek, pause, real position, hardware volume, gapless or DSD. Audirvana may reject it. No bit-perfect certification. Trusted LAN only; never expose to Internet. Turn down analog amplifier before testing.

On Debian/DietPi:
```sh
sudo apt install git python3 curl alsa-utils
git clone https://github.com/tinker-net/Sutge-Render.git
cd Sutge-Render
python3 -m py_compile experimental/renderer.py
aplay -l
ip -4 -br addr
```
Stop the existing renderer temporarily if it owns the DAC (record which service was running first). For a D10s, if listed by ALSA:
```sh
python3 experimental/renderer.py --ip YOUR_PI_LAN_IP --device hw:CARD=D10s,DEV=0
```
Use a PCM WAV-compatible track, disable DSD and gapless in Audirvana if available, verify discovery and Play/Stop. Ctrl+C exits. Restart only the previously active service. No system files are installed. Report console output and Audirvana debug logs. 
