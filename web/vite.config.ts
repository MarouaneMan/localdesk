import { readFileSync } from "node:fs";
import { defineConfig } from "vite";

// Dev server on https://<hostname>.local:8443 using the same cert as the Rust server,
// so the iPhone (with our CA installed) trusts both. Saving a file reloads the page.
export default defineConfig({
  server: {
    host: true,
    port: 8443,
    strictPort: true,
    https: {
      cert: readFileSync("../certs/server.crt"),
      key: readFileSync("../certs/server.key"),
    },
  },
});
