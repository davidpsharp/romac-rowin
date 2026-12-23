# RoMac's icon

By David Sharp. `png.iconset` holds the icon's sizes; `RoMac.icns`, which `make-app.sh` puts in
RoMac.app, is made from them:

    iconutil -c icns apps/romac/icons/png.iconset -o apps/romac/icons/RoMac.icns

(`icon_48x48.png` is kept with the others, but iconutil leaves it out: macOS no longer uses
48 x 48, and shrinks the 64 instead.) The editable masters (SVG) are kept privately with the rest
of the icon suite, which also has RoWin's icon. The suite's own `.icns` files have broken 16 x 16
and 32 x 32 images: always make the `.icns` from the PNGs, as above.
