# InkDeck for the Metalio E-Ink 4 Plus

> **A Metalio-only fork.** This is a modified version of
> [InkDeck (rolohaun/Book32)](https://github.com/rolohaun/Book32) by rolohaun,
> changed from December 2026 for the Metalio E-Ink 4 Plus only. Licensed, like
> the original, under the AGPLv3 or later; see [LICENSE.md](LICENSE.md).
> The other devices the original supports are not built or tested here.

InkDeck turns the Metalio E-Ink 4 Plus into an eReader and audiobook player
with a few everyday apps, managed from a web page on your local network.

| | | |
| --- | --- | --- |
| ![A book page](docs/screenshots/reading.png) | ![Reading settings](docs/screenshots/reading-settings.png) | ![Chapters list](docs/screenshots/chapters.png) |
| ![Audiobooks](docs/screenshots/audiobooks.png) | ![TakeFive word game](docs/screenshots/takefive.png) | ![Main menu](docs/screenshots/menu.png) |

*Screenshots taken from the device's own screen. The book pages are from public-domain books (Project Gutenberg).*

## What this fork adds

- **Bluetooth audio** in full stereo quality, streamed straight from the
  ESP32-S31 (not limited to 16 kHz like the native Bluetooth). The
  headphones' buttons control playback and volume.
- **Audiobooks** app with background playback, so you can listen while you
  read. Swipe up or down through the list; a long one gets a bar of letters to jump by
  title.
- **Reading settings** (swipe up or down on a page) with sliders for text size,
  front light brightness and warmth, darker text options and full
  justification.
- **Chapters list** to jump around the book, with **Back to your place** to
  return to where you were reading.
- **Better text contrast** under the front light (darker page turns).
- **Cleaner layout** for books converted from PDF: paragraphs are no longer
  split mid-sentence, and text no longer overlaps images.
- **Wi-Fi on/off** in Settings > Wi-Fi. Wi-Fi also turns itself off after 10
  minutes unused, to save power.
- **TakeFive**, a five-letter word game.
- Other Metalio fixes.

The original's Inkade game player, Klipper monitor, Todo list and Bluetooth
gamepads (and page turners) are left out, to make room for Bluetooth audio.

## Features

- **eReader** for EPUB books, with illustrations, cover thumbnails and saved
  reading position. It also shows **PDFs and manga or comics (CBZ)**, with
  pinch to zoom.
- **Audiobooks** and **Music**: MP3 files from the MicroSD card, through the
  speaker, Bluetooth earbuds or a Bluetooth speaker.
- **USB drive**: shows the MicroSD card on a computer, to copy books and
  audiobooks without taking the card out.
- **TakeFive** word game.
- **Web interface** for uploading books and music and changing settings.
- **Sleep screen** showing the cover of the book you are reading, or a
  message of your choice.

## Installing

1. Open the **[InkDeck for Metalio installer](https://boyeen.github.io/Book32/)**
   in desktop Chrome or Edge.
2. Connect the Metalio with a USB cable that carries data.
3. Tick **Music** if you want the music player, click **Flash InkDeck**, and
   choose the device's serial port.

Updating this edition keeps your Wi-Fi settings, books and reading progress.
Coming from the stock firmware or the original InkDeck, the internal book
storage starts empty (books on the MicroSD card are kept: the card is never
formatted). Installing replaces the Metalio's stock firmware; back it up first
if you may want it back.

Once installed, later versions can also be installed over Wi-Fi from the
device's main menu (an Update icon appears) or its web page, from this fork's
[releases](https://github.com/Boyeen/Book32/releases). Versions
1.6.0 and 1.6.1 cannot do this: use the browser installer once to leave them.

**Building from source:** `pio run -e metalio_eink4_plus` with
[PlatformIO](https://platformio.org/).

The Metalio E-INK4 Plus is sold by Pockeink.

## First start

Tap the **Wi-Fi** icon, pick your network, type its password on the on-screen
keyboard and tap **Connect**. The device then shows its IP address on the main
menu. Open `http://<that address>/` in a browser to upload books and change
settings.

## Controls

- Tap an icon or a book to open it. While reading, tap the left or right third
  of the page to turn back or forward. Or swipe anywhere on the page: left for
  the next page, right for the previous one. The same swipes move along the
  bookshelf.
- Swipe up or down on a page for Reading settings (text size, light,
  Chapters), and again to close them.
- Tap a picture in a book to see it on the whole screen; a wide one lies
  sideways. Pinch to zoom, drag to move around, and tap to go back.
- The round key, the two touch bars below the screen and the side buttons each
  do what you choose under **Settings > Buttons** (Home, Back, page turns,
  front light, volume and more). By default the volume buttons change the
  volume.
- **Settings > Bluetooth** pairs Bluetooth earbuds or a Bluetooth speaker. With earbuds connected, sound goes to them; otherwise to the
  speaker.
- **Audiobooks** plays the MP3 files in the MicroSD card's `/audiobooks`
  folder: each folder is a book. Playback carries on when you go back to
  reading. To listen with a cover closed over the screen, tap **Touch Off**
  there: touches do nothing and the front light is off until you press any
  button on the side.
- **Music** plays the MP3 files in the card's `/music` folder (upload them on
  the web interface's Music tab, or copy them to the card), with **Shuffle**
  and **Repeat**. Taking the earbuds out pauses the song.
- **Settings > Light & Sound** has the front light, the touch sound's volume,
  the music volume and the vibration strength.

**PDFs and manga**

Upload a PDF, CBZ or ZIP of page images in the web interface. Your browser
turns it into pages sized for the device before uploading, so any PDF works,
including scanned ones. A CBZ copied straight to the MicroSD card also opens
if its pages are plain JPEG or PNG.

- Pinch to zoom (up to 4x), drag to move around a zoomed page, swipe to turn
  the page.
- Tap the middle to zoom in on that spot, and again to zoom back out.
- **Manga page order** turns pages right to left. It is in the web interface's
  reader settings and on the device under Settings > Reading display.

## Credits

InkDeck was created by [rolohaun](https://github.com/rolohaun/Book32); see the
original for the other devices it supports (Book32, Seeed Studio Sticky,
LILYGO T5 and a Raspberry Pi edition), the Inkade game player, the Klipper
monitor and Todo list, and its releases.

## License

InkDeck is licensed under the GNU Affero General Public License, version 3 or
later; see [LICENSE.md](LICENSE.md) and [COPYING](COPYING). It includes
third-party code under its own licenses, listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
