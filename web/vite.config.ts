import { readFileSync } from "node:fs";
import { homedir } from "node:os";
import { join } from "node:path";
import { defineConfig } from "vite";

// The server binary embeds `vite build` output and serves it on :8443 (crates/server/build.rs).
// `npm run dev` is for working on the client: https://<hostname>.local:8444 with the same
// cert, reloading the page on every save. The certs are only read for the dev server, so a
// build works without them. Same place as the server: scripts/make-cert.sh writes them there.
const certs = join(process.env.XDG_CONFIG_HOME || join(homedir(), ".config"), "localdesk");

export default defineConfig(({ command }) => ({
  server:
    command === "serve"
      ? {
          host: true,
          port: 8444,
          strictPort: true,
          https: {
            cert: readFileSync(join(certs, "server.crt")),
            key: readFileSync(join(certs, "server.key")),
          },
        }
      : undefined,
}));
