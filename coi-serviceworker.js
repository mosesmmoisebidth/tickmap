// Cross-origin isolation for static hosts (GitHub Pages cannot send custom headers).
// Loaded as a page script it registers itself as a service worker; as the worker it re-serves
// every same-origin response with COOP/COEP headers. After one reload the page is
// crossOriginIsolated and SharedArrayBuffer is available. Locally, dev-server.mjs sends the
// headers itself and this script does nothing.
if (typeof window === 'undefined') {
  self.addEventListener('install', () => self.skipWaiting());
  self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));
  self.addEventListener('fetch', (e) => {
    const req = e.request;
    if (req.cache === 'only-if-cached' && req.mode !== 'same-origin') return;
    if (new URL(req.url).origin !== self.location.origin) return;
    e.respondWith(
      fetch(req).then((res) => {
        if (res.status === 0) return res;
        const headers = new Headers(res.headers);
        headers.set('Cross-Origin-Embedder-Policy', 'require-corp');
        headers.set('Cross-Origin-Opener-Policy', 'same-origin');
        headers.set('Cross-Origin-Resource-Policy', 'same-origin');
        return new Response(res.body, { status: res.status, statusText: res.statusText, headers });
      }),
    );
  });
} else {
  const src = document.currentScript && document.currentScript.src;
  (async () => {
    if (window.crossOriginIsolated || !window.isSecureContext || !('serviceWorker' in navigator) || !src) return;
    try {
      const reg = await navigator.serviceWorker.register(src);
      const reload = () => {
        if (sessionStorage.getItem('tickmap-coi-reload')) return;  // never loop
        sessionStorage.setItem('tickmap-coi-reload', '1');
        location.reload();
      };
      if (reg.active && !navigator.serviceWorker.controller) reload();
      navigator.serviceWorker.addEventListener('controllerchange', reload);
    } catch (err) {
      console.warn('TickMap: cross-origin isolation unavailable, running single-threaded', err);
    }
  })();
}
