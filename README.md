# JC3248W535 — ESP-IDF 5.5 + LVGL 9.0

Graphic demonstration about tactile screen **Guition JC3248W535** (3,5 pouces).

<img src="docs/ecran.png" alt="Ecran" width="300" />
![Écran de la démonstration](docs/ecran.png)

## Matériel

| Élément | Détail |
|---|---|
| Carte | Guition JC3248W535 (JC3248W535C / JC3248W535EN) |
| Microcontrôleur | ESP32-S3 (module N16R8 : 16 Mo de flash, 8 Mo de PSRAM octale) |
| Écran | IPS 3,5 pouces, 320 × 480 pixels, couleurs RGB565 |
| Contrôleur écran et tactile | AXS15231B (une seule puce pour les deux) |
| Liaison écran | QSPI (SPI sur 4 lignes de données) à 32 MHz |
| Liaison tactile | I2C à 400 kHz, adresse 0x3B |

## Logiciel

| Élément | Version |
|---|---|
| ESP-IDF | 5.5 (checker with 5.5.4) |
| LVGL | 9.0.0 |
| Cible | `esp32s3` |

The libraries are defined in `main/idf_component.yml`.

## Ce qu'affiche la démonstration

- un titre et un sous-titre ;
- une carte « Formes graphiques » avec un rectangle arrondi, un cercle, un carré et une ligne ;
- du texte dans plusieurs tailles de police Montserrat ;
- un bouton « Touchez-moi » qui compte les appuis sur l'écran tactile.

## Used libraries

### Screen : `espressif/esp_lcd_axs15231b` (1.0.0)

Pilote d'Espressif pour la puce AXS15231B. Il s'appuie sur `esp_lcd`, le système
d'écrans intégré à ESP-IDF :

- `esp_lcd_new_panel_io_spi()` crée la liaison QSPI ;
- `esp_lcd_new_panel_axs15231b()` crée l'écran, avec la séquence d'initialisation
  du fichier `main/lcd_init_cmds.h` ;
- `esp_lcd_panel_draw_bitmap()` envoie les pixels.

LVGL dessine l'écran complet dans un buffer en PSRAM. L'image est ensuite envoyée
à l'écran par bandes de 40 lignes, à travers deux petits buffers DMA en RAM interne.

### Tactil : `espressif/esp_lcd_touch` (1.2.1)

Bibliothèque générique d'Espressif pour les écrans tactiles. Le pilote du tactile
AXS15231B est fourni par le composant `esp_lcd_axs15231b`
(`esp_lcd_touch_new_i2c_axs15231b()`). Le bus I2C utilise le pilote `driver/i2c_master.h`
d'ESP-IDF, et LVGL lit la position du doigt grâce à un périphérique d'entrée (`lv_indev`).

### Graphic interface : `lvgl/lvgl` (9.0.0)

LVGL est configurée par `menuconfig` (valeurs par défaut dans `sdkconfig.defaults`).

## Pins

| Signal | GPIO |
|---|---:|
| Écran CS | 45 |
| Écran SCLK | 47 |
| Écran D0 / D1 / D2 / D3 | 21 / 48 / 40 / 39 |
| Rétroéclairage | 1 (actif à l'état haut) |
| Tactile SDA | 4 |
| Tactile SCL | 8 |
| Tactile RST | 12 |
| Tactile INT | 11 (non utilisé, lecture par scrutation) |

## Build and flash

idf.py set-target esp32s3
idf.py build
idf.py -p PORT flash monitor


## References

- First version by ChatGPT's OpenAI (It's nice to make a big project with some errors)
- Corrections by Claude's Anthropic (It's the best about program)
- Example Arduino (Arduino_GFX) : https://github.com/moononournation/Arduino_GFX
- Project ESP-IDF + LVGL 8 for the same circuit : https://github.com/NorthernMan54/JC3248W535EN

