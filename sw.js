const CACHE_NAME = 'hive-pwa-v3'; // Поднимайте версию (v4, v5...) при каждом обновлении файлов
const ASSETS = [
  './',
  './index.html',
  './manifest.json'
  // Если добавили PNG-иконки, раскомментируйте строки ниже:
  './icon-192.png',
  './icon-512.png'
];

// Установка и кэширование основных файлов интерфейса
self.addEventListener('install', (e) => {
  self.skipWaiting();
  e.waitUntil(
    caches.open(CACHE_NAME).then((cache) => cache.addAll(ASSETS))
  );
});

// Активация и удаление старых версий кэша
self.addEventListener('activate', (e) => {
  e.waitUntil(
    caches.keys().then((keys) =>
      Promise.all(
        keys.filter((key) => key !== CACHE_NAME).map((key) => caches.delete(key))
      )
    )
  );
  self.clients.claim();
});

// Перехват сетевых запросов
self.addEventListener('fetch', (e) => {
  const url = new URL(e.request.url);

  // 1. Честный ping-запрос (и любые запросы с no-store) НЕ кэшируем — пусть идет сразу в сеть
  if (url.searchParams.has('ping') || e.request.cache === 'no-store') {
    e.respondWith(fetch(e.request));
    return;
  }

  // 2. Остальные файлы интерфейса отдаем из кэша (для мгновенной работы офлайн)
  e.respondWith(
    caches.match(e.request).then((res) => res || fetch(e.request))
  );
});
