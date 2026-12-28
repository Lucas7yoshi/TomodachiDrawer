# Tomodachi Drawer for Flipper Zero

Draws a TomodachiDrawer image on a Nintendo Switch using a Flipper Zero instead
of an RP2040 or ESP32-S3 board. The Flipper plugs into the Switch and acts as a
wired controller.

## What you need

- A Flipper Zero with a microSD card
- A USB-C cable (and a USB-C adapter if the Switch is not in its dock)
- The TomodachiDrawer desktop app

## 1. Install the app

Build it with [uFBT](https://github.com/flipperdevices/flipperzero-ufbt):

```sh
python3 -m pip install --upgrade ufbt
cd TomodachiDrawer.Firmware.Flipper
ufbt
```

Then install it in one of these ways:

- In the TomodachiDrawer desktop app, open the **Flipper** tab and press
  **Install Flipper App**. The desktop app finds `tomodachi_drawer.fap` in a
  `Flipper` folder next to it. Building the desktop app after `ufbt` puts it
  there.
- Copy `dist/tomodachi_drawer.fap` to `/ext/apps/Games/` on the Flipper with
  qFlipper.
- With the Flipper connected to the PC, run `ufbt launch` to build, install and
  start it in one step.

If the Flipper says the app is outdated or the API does not match, run
`ufbt update` and update the Flipper firmware so both are the same version, then
build again.

## 2. Copy a drawing to the Flipper

1. Connect the Flipper to the PC and leave it on its desktop screen. Close
   qFlipper, because only one program can talk to the Flipper at a time.
2. Open your image in the TomodachiDrawer desktop app and set it up as usual.
3. Open the **Flipper** tab and press **Export To Flipper!**. The drawing is
   saved on the SD card under the name of the image. Exporting an image with
   the same name again replaces it.

If the desktop app does not find the Flipper, do it by hand: choose
**Export to .tdld** on the Flipper tab (or **File -> Export to .tdld...**), then
copy the file to `/ext/apps_data/tomodachi_drawer/` on the Flipper SD card with
qFlipper. Create the folder if it does not exist.

## 3. Draw it

1. On the Switch, enable **Wired Pro Controller Communication** in the system
   settings.
2. Open Palette House in "pro" mode, zoom out, put the cursor in the top left of
   where the drawing should go, and set the top colour to black.
3. On the Flipper, open **Apps -> Games -> Tomodachi Drawer** and select your
   `.tdld` file.
4. Plug the Flipper into the Switch. Drawing starts about three seconds after
   the Switch detects it.
5. Wait for the progress bar to finish. The Flipper shows **Done!** when the
   drawing is complete.

Press **Back** at any time to stop. To draw again, open the app and select the
file again.

## Good to know

- While the app is open the Flipper is only a controller, so qFlipper and the
  desktop app cannot reach it. Close the app to get the normal USB connection
  back.
- The app only works when plugged into a Switch. A PC rejects the controller's
  reports, so there the app stays on **Connected, starting...**.
- **USB connection lost** means the Switch stopped talking to the Flipper.
  Check the cable and start again.
- **TDLD file is corrupt** or **Not a version 3 TDLD file** means the file was
  not exported by a current TomodachiDrawer. Export it again.
