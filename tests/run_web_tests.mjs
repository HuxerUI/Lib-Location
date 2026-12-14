import { pathToFileURL } from "node:url";

const modulePath = process.argv[2];
if (!modulePath) {
  console.error("Usage: node run_web_tests.mjs <path-to-location_web_tests.mjs>");
  process.exit(1);
}

const { default: createApp } = await import(pathToFileURL(modulePath).href);
const instance = await createApp();
const exitCode = instance._huxerui_location_run_web_tests();
process.exit(exitCode);
