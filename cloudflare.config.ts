export default {
  worker: {
    name: "ezclip-dev",
    compatibilityDate: "2025-10-01",
    // ezclip.dev is attached in Cloudflare. CI only updates this Worker's assets.
    workersDev: false,
  },
};
