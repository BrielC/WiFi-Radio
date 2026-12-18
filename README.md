# WiFi-Radio
This is a WiFi radio that is using a ESP32-S3 and a PCM5100 as main components. To select the different stations it is using a rotary encoder and its using a 16x2 LCD display as output device. It is currently loaded with 45 radio stations of which the most is in the Afrikaans language.

**Radio Streams**
Radio station URLs can be found using the following links:

https://fmstream.org/index.php

https://www.radio-browser.info/map

https://streamurl.link/country/

https://www.worldsradio.com/


WiFi logic:
1. Up to 3 WiFi networks (slots 1, 2, 3) are saved in flash.
2. At power-up the radio connects to the strongest saved
   network that is in range.
3. If none connects, the on-device WiFi setup starts.
4. Holding the encoder button at power-up forces the setup.
5. In the setup, after choosing a network you choose which
   slot it goes in (overwriting what is there), then type
   its password on LCD line 2.
6. WiFi power saving is switched off (smoother streaming)
   and a lost WiFi connection is restored automatically.
