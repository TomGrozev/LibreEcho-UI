/*
 * Rows a product adds to the About page's supported-devices table, each
 * [device, codename, SoC, status]. The shared file adds none. stage-web copies
 * src/adapter/targets/<target>/web/ over web/ when a target has that tree, so a
 * model appears only in the image built for it.
 */
globalThis.LIBREECHO_SUPPORTED_DEVICES = [];
