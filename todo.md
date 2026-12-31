# Termix — yüksek FPS remote desktop render motoru

Çalışma planı ve ilerleme takibi. Detaylı mimari notlar: [`docs/rdp-architecture-notes.md`](docs/rdp-architecture-notes.md)

## Temel karar

Guacamole/guacd yolu **kaldırılmıyor**. Yanına ikinci bir render yolu ekleniyor.
Seçim **host bazlı bir bayrağa** bağlı, varsayılan her zaman Guacamole.

İki farklı "yan yana" şekli kullanılıyor:

- **Ayrı protokol tipi** (`stream`) — mevcut RDP koduna hiç dokunmaz. → Faz 1
- **Aynı `rdp` tipi + render motoru seçimi** — aynı tab, aynı RBAC, farklı render component'i. → Faz 3

---

## Faz 0 — Keşif ✅

- [x] Backend modül kaydı ve yükleme sırası
- [x] RDP akışının uçtan uca zinciri (dosya + satır)
- [x] `connectionDefaultSettings` ve override zinciri
- [x] Protokol tipi tanımları + yeni tip için dosya listesi
- [x] Host şeması ve field-level encryption katmanı
- [x] Yetkilendirme (REST + WS asimetrisi)
- [x] Session sharing mekanizması (guacd `join` bağımlılığı)
- [x] Frontend render katmanı ve tab seçimi
- [x] Test altyapısı
- [x] `docs/rdp-architecture-notes.md` yazıldı
- [x] Risk listesi verildi

---

## Faz 1 — Yeni protokol tipi: `stream` (embed)

Harici bir WebRTC masaüstü yayınını (Selkies, neko vb.) Termix host'u olarak kaydetme.
Kapsam dışı: signaling, medya, transcode.

### Şema (üç DB)

- [x] `src/backend/database/db/schema.ts` — `hosts` tablosuna `stream` kolonları
- [x] `src/backend/database/db/index.ts` — `sshDataMigrations` dizisine ALTER satırları
- [x] `src/backend/utils/field-crypto.ts` — `streamPassword` → `ssh_data` şifreli alan Set'i
- [x] `npm run schema:generate` → `schema.pg.ts`, `schema.mysql.ts`
- [x] `npm run schema:migrations` → `drizzle/postgres/`, `drizzle/mysql/`
- [x] `npm run verify:dialect` — 2026-10-10'da gerçek Postgres 16 ve MySQL 8
      konteynerlerine karşı koşturuldu, ikisi de geçti (5 sn / 57 sn). Depo
      testleri de her iki motora karşı geçti: 36 dosya, 220 test.
      Migration SQL'leri üretildi ve gözden geçirildi; canlı DB'de doğrulama bekliyor.

### Backend

- [x] `src/backend/database/routes/host.ts` — create / update / get alan geçişleri
- [x] `src/backend/database/routes/host-normalizers.ts` — normalize + `enableX` fallback
- [x] `src/backend/database/routes/host-bulk-routes.ts` — import / export
- [x] Paylaşılan host credential akışı — **bilinçli kapsam kararı:** `stream` credential'ları
      sahibe özel. Alıcı `streamUrl`/`streamPath` görür, credential görmez. Faz 1'de credential
      zaten iframe'e enjekte edilmiyor, dolayısıyla işlevsel kayıp yok. Faz 2'de signaling
      credential'a ihtiyaç duyarsa `shared-host-secrets-*` akışına eklenecek.
- [x] Session sharing: `stream` bilinçli olarak **desteklenmiyor** (whitelist'e eklenmiyor)

### Frontend

- [x] `src/types/index.ts` — `ConnectionType`, `SSHHost` alanları
- [x] `src/types/ui-types.ts` — `TabType`, `Host` alanları
- [x] `src/ui/lib/host-connection-tabs.ts` — `stream` case'leri
- [x] `src/ui/shell/tabUtils.tsx` — `tabIcon` + `renderTabContent` + lazy component
- [x] **Yeni:** `src/ui/features/stream/StreamApp.tsx` — iframe render
- [x] `src/ui/sidebar/SidebarTree.tsx` — protokol rozeti + açma butonları
- [x] `src/ui/sidebar/HostEditor*.tsx` — host formu alanları (base URL, path, credential)
- [x] `src/ui/sidebar/HostManagerData.ts`, `HostManagerTabs.tsx`, `HostsPanel.tsx`
- [x] `src/ui/AppShell.tsx` — tab restore filtresi, default host objeleri
- [x] `src/ui/shell/CommandPalette.tsx`, homepage widget'ları
- [x] `src/ui/lib/connection-origin.ts` — `stream` için origin kararı
- [x] `src/ui/locales/en.json` — i18n anahtarları (hard-code string yok)

### Uyumluluk doğrulaması

- [x] RBAC — paylaşılan host'ta `stream` açılıyor / yetkisizde 403
- [x] Klasör, tag, favori (pin) sistemleri
- [x] Split-screen ve tab restore — split içerik `renderTabContent` portal'ıyla geliyor
      (protokolden bağımsız), `open-tabs.ts` tab tipini whitelist'siz geçiriyor
- [ ] Electron standalone modu — kod yolu incelendi (stream URL'i doğrudan renderer yüklüyor,
      backend devrede değil, `connection-origin` uygulanmıyor) ama **Electron ile çalıştırılmadı**

### Test / kalite

- [x] Backend testi — normalizer / repository
- [x] Frontend testi — `stream-url.ts` (saf yardımcı) + `HostEditorData` stream payload'ı.
      `StreamApp` component'inin kendisi için test yok — repo deseni saf fonksiyonları test ediyor
- [x] `npm run lint` (exit 0) · `npm test` (203 dosya / 1470 test) · `npm run build` temiz
- [x] `tsc --build` hata sayısı baseline ile karşılaştırıldı: 317 → 318
      (+1 = `StreamApp.tsx`'te `@/types` importu, GuacamoleApp/tabUtils ile aynı mevcut desen)
- [x] Biome + Prettier temiz
- [x] Conventional commit'ler, küçük parçalar hâlinde

**Çıktı:** çalışan demo + ne test edildiğinin özeti → **DUR, onay bekle**

---

## Faz 2 — WebRTC signaling gateway

Termix medyaya hiç dokunmaz, sadece signaling'i proxy'ler. Yayıncı-başına adapter.

### Protokol bulguları (kaynak koddan doğrulandı)

**neko** (`m1k1o/neko`) — tam WebRTC:

- Zarf: `{"event": "<ad>", "payload": {...}}` (`server/pkg/types/websocket.go`)
- Auth: cookie · `Authorization: Bearer <token>` · `?token=` (`server/internal/session/auth.go:59-81`)
- Token `POST /api/login` ile alınıyor (`server/internal/api/router.go:41`)
- Akış: istemci `signal/request` `{video,audio}` → sunucu `signal/provide` `{sdp, iceservers, video, audio}`
  (teklif sunucudan geliyor) → istemci `signal/answer` `{sdp}` → iki yönlü `signal/candidate`
- `signal/restart` mevcut → **ICE restart bedava geliyor**
- `iceservers` sunucudan geliyor → TURN'ü neko kendi veriyor, Termix'in ayrıca yapılandırması gerekmiyor

**Selkies** (`selkies-project/selkies`) — WebRTC artık **opt-in**:

- README: _"streams over plain WebSockets by default, with WebRTC available as an opt-in transport"_
- WebRTC modunda gstwebrtc tarzı metin protokolü (`src/selkies/webrtc_signaling.py`):
  `HELLO <peer_type> {"server_token":...}` → `HELLO` → `SESSION_START <peer_id>` →
  sonrası `<peer_id> {"sdp":{"type","sdp"}}` / `<peer_id> {"ice":{"candidate","sdpMLineIndex"}}`
- Auth: WS handshake'te HTTP Basic Auth **veya** HELLO metadata'sında `server_token`

**Açık karar:** Selkies'in varsayılan modu (WebSocket + WebCodecs, STUN/TURN yok) mimari olarak
CLAUDE.md'nin **Faz 3** tarifine denk düşüyor. Selkies adapter'ı hangi moda yazılacak, kullanıcıya soruldu.

### Backend

- [x] `src/backend/hosts/webrtc/` modülü — `guacamole-server.ts` pattern'ı, kendi portu
- [x] `starter.ts`'e koşullu import (guacamole bloğu deseni, hata yutulur)
- [x] `docker/Dockerfile` EXPOSE + `nginx.conf` / `nginx-https.conf` WS location bloğu
- [x] **JWT doğrulaması `terminal/index.ts:270-347` deseniyle** (guac'ın token-only modeli değil)
- [x] `PermissionManager.canAccessHost(userId, hostId, "connect")` kontrolü
- [x] `SignalingAdapter` arayüzü — `src/backend/hosts/webrtc/signaling-adapter.ts`
- [x] neko adapter — `src/backend/hosts/webrtc/neko-adapter.ts`
- [x] Selkies adapter — `src/backend/hosts/webrtc/selkies-adapter.ts` (**WebRTC opt-in modu** seçildi)
- [x] Credential'lar backend'de kalır — tarayıcı yayıncının parolasını hiç görmez
- [x] Medya Termix üzerinden geçmiyor — Termix backend'i %0.30 CPU ölçüldü

### Şema

- [x] `streamMode` kolonu: `"embed"` (Faz 1, varsayılan) | `"webrtc"` (Faz 2)
- [x] `streamPublisher` kolonu: `"selkies"` | `"neko"`
- [x] Üç DB için migration + `field-crypto` gözden geçirmesi
- [x] Varsayılan `embed` — mevcut Faz 1 host'ları etkilenmez

### Frontend

- [x] `RTCPeerConnection` + `<video>`, `guacamole-common-js` bu yolda yüklenmiyor
      (Faz 1'de ayrı chunk zaten doğrulandı)
- [x] Input (klavye/fare) — **neko tamam**: `keysym.ts` (X11 keysym eşlemesi),
      `stream-input.ts` (pointer/klavye/tekerlek, koordinat ölçekleme, takılı tuş temizliği),
      `control/request` ile kontrol alma. 16 test.
- [x] Input — **Selkies tamam**: girdi data channel'da CSV metin (`binaryType` sadece
      sunucudan gelen veri için). Format `input_handler.py` `_dispatch_message`'tan çıkarıldı:
      `kd,<keysym>` · `ku,<keysym>` · `kr` · `m,<x>,<y>,<mask>,<magnitude>`, fare bit maskesi
      ve pulse'lu scroll bitleri dahil.
- [x] `StreamApp` içinde mod dallanması: `embed` → iframe, `webrtc` → peer connection
- [x] Bağlantı kopması, yeniden bağlanma, ICE restart (neko'da `signal/restart`)
- [x] TURN — neko `signal/provide` içinde kendi `iceservers`'ını gönderiyor ve gateway bunu
      tarayıcıya aktarıyor; ayrı host bazlı TURN alanına gerek kalmadı
- [x] Session sharing bu yolda yok → paylaş butonu kapalı (Faz 1'de `SHAREABLE_TAB_TYPES` ile çözüldü)

### Ölçüm

> Signaling ve input canlı neko'ya (Docker) karşı uçtan uca doğrulandı — aşağıya bak.
> FPS/gecikme rakamları gerçek bir tarayıcı gerektiriyor; adımlar `docs/` altında.

- [x] FPS — **1080p'de ~60** (`NEKO_MAX_FPS=60` ile; neko varsayılanı 25'te sabitliyor)
- [ ] Uçtan uca gecikme — jitter buffer ~60–70 ms + decode ~4–5 ms ölçüldü;
      **fiziksel gecikme ölçülmedi**. LAN/WAN yok, her şey tek makinede loopback.
- [x] Sunucu CPU — **Termix backend %0.30**, akış sürerken (neko aynı anda ~%240).
      Medyanın Termix'ten geçmediği hem CPU'yla hem ICE candidate pair'le doğrulandı.
- [x] ~~Guacamole yolu ile karşılaştırma~~ — **yapılamaz, Faz 4'te gerekçelendirildi.**
      Stream yolu bir Windows RDP host'una bağlanamaz; harici bir WebRTC yayıncısı
      (neko, Selkies) ister. Aynı hedefte iki yolu birden ölçmek mümkün değil, o
      yüzden bu yolun kendi ölçümü ayrı duruyor
      ([`stream-webrtc-measurement.md`](docs/stream-webrtc-measurement.md)).
      Guacamole ↔ Direct H.264 karşılaştırması ise **yapıldı**, bkz.
      [`phase4-comparison.md`](docs/phase4-comparison.md).

**Çıktı:** ölçüldü → [`docs/stream-webrtc-measurement.md`](docs/stream-webrtc-measurement.md)
Kod tarafı bitti. Açık kalanlar: fiziksel gecikme, gerçek LAN/WAN, Guacamole karşılaştırması,
ve FPS ile birlikte artan jitter buffer gecikmesinin sebebi.

**DUR, onay bekle**

---

## Faz 3 — FreeRDP 3 + WebCodecs (deneysel)

guacd olmadan gerçek RDP, 60fps hedefi. Riskli.

### Faz başı — tamamlandı

- [x] Referans implementasyon araştırıldı: [`qxsch/freerdp-web`](https://github.com/qxsch/freerdp-web)
      (Apache-2.0, aktif). Native FreeRDP3 + tipli binary wire format + WebCodecs
      `VideoDecoder` + OffscreenCanvas worker + AudioWorklet ring buffer — CLAUDE.md'nin
      tarif ettiği mimarinin birebir karşılığı.
- [x] **Eksik kalacak özellik listesi** → [`docs/phase3-direct-rdp-gaps.md`](docs/phase3-direct-rdp-gaps.md)

### Faz başı bulguları

- **AVC444 tuzağı doğrulandı.** Referans sunucuda FFmpeg ile 4:2:0'a transcode ediyor,
  yani CLAUDE.md'nin "CPU maliyeti geri gelir" dediği yolu seçmiş. Biz AVC420 zorlayacağız.
- **FreeRDP3 kaynaktan derlenmeli** (`-DWITH_FFMPEG=ON`). Dağıtım paketlerinde H.264 yok.
- **COOP/COEP çakışması.** `SharedArrayBuffer` cross-origin isolation ister; `COEP: require-corp`
  Faz 1'in iframe embed modunu kırar. Ses ve progressive codec ilk prototipte kapsam dışı
  bırakılırsa gerekmiyor.

### Kararlar (verildi)

- [x] Yardımcı process: **bağımsız C executable**. Python bağımlılığı yok, native addon yok,
      Node onu spawn eder ve binary wire format'ı soket üzerinden konuşur.
- [x] Dağıtım: **ayrı sidecar konteyner**, guacd'nin bugünkü konumu gibi. Ana Termix imajı büyümez.

### Pass-through doğrulandı

- [x] FreeRDP 3 kaynağından teyit edildi: `RdpgfxClientContext.SurfaceCommand` callback'i
      AVC420'de ham H.264 bitstream'ini `cmd->extra` ile veriyor, decode etmeden.
      Detay ve tuzaklar → `docs/phase3-direct-rdp-gaps.md` §5

### Backend

- [x] FreeRDP3 yardımcı process (native addon değil — çökme izolasyonu için)
- [x] AVC420 zorla, H.264 NAL'ları **decode etmeden** geçir
- [x] Binary wire format (magic header deseni)
- [x] Yeni WS modülü, JWT + `canAccessHost` (Faz 2 gateway'i örnek)
- [x] Jump host tüneli — `src/backend/hosts/rdp-direct/jump-tunnel.ts`.
      guacd yolunun mekanizması yeniden kullanıldı (`createJumpHostChain`,
      `resolveJumpTunnelEndpoint`). **Gerçek bir jump host'la denenmedi.**
- [x] Gerçek RDP sunucusuna bağlanıyor — kimlik doğrulama, GFX kanalı ve
      `ResetGraphics` çalışıyor; oturum ayakta kalıyor
- [x] **H.264 akıyor ve ekrana çiziliyor** — Windows 11 hedefinde oturumun
      %100'ü pass-through üzerinden geçiyor. Teşhis süreci:
      [`docs/phase3-handoff.md`](docs/phase3-handoff.md)
- [x] `update->DesktopResize` kaydı — GDI assert edip süreci `abort()` ediyordu
- [x] AVC420 dışı codec'te oturum ölmüyor; codec histogramı loglanıyor
- [x] **10.x capset reklamı** — "sadece AVC420" istemek 8.0'a düşürüyordu ve
      8.0'da H.264 yok. Şimdi 10.7 onaylanıyor
- [x] AVC444 luma pass-through (`LC=2` atlanıyor) — 4:2:0'a düşüş, decode yok

### Frontend

- [x] WebCodecs `VideoDecoder` + `OffscreenCanvas` worker'da (ana thread'de çizim yok)
- [x] RDP **scan code** eşlemesi (Faz 2'deki X11 keysym tablosu burada işe yaramıyor)
- [x] Fare + tekerlek
- [x] Host formunda render motoru seçimi, **varsayılan Guacamole**

### Sonraya

- [ ] WebTransport (HTTP/3 datagram) — WebSocket HOL blocking için
- [x] Pano (metin) — `CLIP`, çift yönlü. `SharedArrayBuffer` gerektirmediği için
      COOP/COEP kararına girmedi
- [x] Ses ve yazdırma — Faz 6'da yapıldı (bkz. aşağısı); COOP/COEP kararına
      girmedi, ikisi de `SharedArrayBuffer` gerektirmedi

### Ölçüm

- [x] Köprü tarafı FPS + codec dağılımı (5 sn'de bir)
- [x] Tarayıcı tarafı çizilen FPS (`onStats` → `statsLogger`)
- [x] İlk rakamlar → [`docs/phase3-measurements.md`](docs/phase3-measurements.md)
- [x] Sunucu CPU / bant genişliği → Faz 4 karşılaştırması
- [x] Guacamole karşılaştırması → [`docs/phase4-comparison.md`](docs/phase4-comparison.md)
- [x] Sabit çözünürlük — ölçümü tekrarlanabilir kılmak için
- [ ] Uçtan uca gecikme (fiziksel ölçüm gerekiyor)

### Canlı doğrulananlar

- [x] Rect konumlandırma — tıklanan yere gidiyor, yazılan harf doğru yerde
- [x] Klavye / fare uçtan uca — `Ctrl+A`, `Ctrl+C`, ok tuşları, tekerlek
- [x] Uzak imleç şekli (boyutlandırma oku, I-beam)
- [x] Ayrılmış kısayollar (Keyboard Lock, Chrome'da)

**Çıktı:** eksik özellik listesi (`docs/phase3-direct-rdp-gaps.md`), çalışan
prototip ve ilk ölçümler (`docs/phase3-measurements.md`). Faz 3'ün ana sorusu
— guacd'siz, sunucuda decode/re-encode olmadan RDP — **cevaplandı.**

**DUR, onay bekle**

---

## Faz 4 — Ölçüm ve sertleştirme

- [x] Guacamole yolunda FPS ölçümü (`client.onsync`, pasif)
- [x] Guacamole ↔ direct karşılaştırması: FPS, sunucu CPU, bant genişliği
      → [`docs/phase4-comparison.md`](docs/phase4-comparison.md)
- [ ] Uçtan uca gecikme (fiziksel ölçüm gerekiyor)
- [x] `stream` yolu aynı hedefe bağlanamadığı için üç yollu tablo mümkün değil;
      kendi ölçümü Faz 2'de alındı
- [x] ~~Yeni yol başarısız olursa Guacamole'e otomatik geri düşme~~ —
      **yapılmayacak, kullanıcı kararı.** Direct yol çalışmıyorsa hata
      gösterilecek. Gerekçe: sessiz geri düşme "neden yavaş" sorusunu görünmez
      kılar ve host bazlı seçimin anlamını ortadan kaldırır. Faz 3'ün teşhis
      süreci (capset pazarlığı, AVC444, imleç) sessiz bir geri düşme olsaydı
      hiç fark edilmezdi. Kullanıcı hangi yolu istediğini host formunda zaten
      açıkça seçiyor.
- [x] Belgeleme: kurulum, gereksinimler, hangi host tipinde hangi yol
      → [`docs/direct-rdp-setup.md`](docs/direct-rdp-setup.md)
- [x] ~~Upstream PR hazırlığı~~ — **yapılmayacak, kullanıcı kararı.** Bu iş
      upstream'e sunulmayacak; çalışma bu depoda kalıyor.

---

## Faz 5 — Optimizasyon ve eksik özellikler

Faz 4 onaylandıktan sonra, kullanıcı isteğiyle.

### Piksel yolunun bant genişliği (H.264 politikası kapalı)

Windows politika kapalıyken karma çalışıyor: ekranın video benzeri kısmını
H.264, geri kalanını ClearCodec ve progressive ile çiziyor. İkincisi köprüde
decode edilip piksel olarak gidiyor — 580 MB/dk'dan 41 MB/dk'ya indi.

- [x] Uyarlanabilir flush — küçük güncellemeler saati beklemiyor
- [x] WebP encode, tarayıcıda `createImageBitmap` ile native decode (4.1x)
- [x] İçeriğe göre kayıplı/kayıpsız seçimi (**14.2x**), metin kayıpsız kalıyor
- [x] Ölçüm ve gerekçe → [`docs/phase3-measurements.md`](docs/phase3-measurements.md)
- [x] ~~ClearCodec/progressive'i WASM ile tarayıcıda decode etmek~~ —
      **ölçüldü ve kapatıldı.** Kazanç WebP öncesi 4.2x, sonrası **1.25x**.
      FreeRDP codec modülünü emscripten ile derlemek + GFX yüzey modelini
      tarayıcıda yeniden kurmak, %25 için değmez. Ucuz çözüm pahalı olanı
      gereksiz kıldı.

### Eksik özellikler

- [x] Oturum kaydı — köprünün kendi wire akışı diske yazılıyor, oynatma aynı
      decoder'a geri veriyor. Tam ekran düğmesi dahil
- [x] Ses — `librdpsnd-client-termix.so` cihaz eklentisi, AudioWorklet ile
      sınırlı kuyruk. Kayıtlar da sesli
- [x] Yazdırma — `libprinter-client-termix.so` PostScript alıyor, ghostscript
      PDF'e çeviriyor, tarayıcı indiriyor. Host bazlı toggle, varsayılan kapalı
- [x] ~~Sürücü yönlendirme~~ — **yapılmayacak, kullanıcı kararı.** guacd'nin
      yaptığı da konteyner içi bir klasör; Termix'in dosya yöneticisi bu
      host'lara zaten erişiyor
- [x] Sesli bir oturumu kaydedip oynatmak — kullanıcı doğruladı, kayıtlar sesli
- [ ] Yazıcının birden fazla Windows sürümünde denenmesi. Yazdırma rdpdr
      üzerinden gidiyor ve rdpdr isteğe bağlı değil: yüklenemeyen bir cihaz
      **tüm bağlantıyı** düşürüyor. Varsayılanın kapalı olma sebebi bu

### Bulunan, düzeltilmeyen

- [x] `--bg-base` ve `--foreground-secondary` bu fork'un eklentilerinden
      kaldırıldı (2026-10-11): yerlerine gerçekten tanımlı Tailwind sınıfları
      (`bg-background`, `text-muted-foreground`) kullanılıyor. Upstream'in
      kendi kullanımlarına dokunulmadı — core'da tanımlamak beş bileşeninin
      görünümünü değiştirirdi

---

## Faz 6 — Upstream 2.7.1 ve yayın

- [x] Upstream 2.7.0 ve 2.7.1 birleştirildi (30 çakışma). Upstream migration geçmişini
      baştan üretmişti; bizim kolonlar tek migration olarak yeniden üretildi (sqlite `0011`,
      pg/mysql `0015`). `SidebarTree` upstream'de `tree/` dizinine bölünmüştü, stream desteği
      yeni yapıya taşındı. Geri dönüş dalı: `backup/pre-upstream-2.7.1`
- [x] Fork: [yusufklncc/Termix](https://github.com/yusufklncc/Termix), remote adı `fork`.
      `origin` upstream'dir, oraya push yapılmaz
- [x] Docker Hub: `yusufklncc/termix` (`2.7.1-rdp.2`) ve `yusufklncc/termix-rdp-bridge`
      (`2.7.1-rdp.1`), ikisi de `latest`. Etiket şeması `<upstream sürümü>-rdp.<n>`
- [x] Sunucu kurulumu: tek dosyalık compose, `ENABLE_SSL`, `https://SUNUCU:8443`. Direct RDP
      sunucuda çalıştığı doğrulandı
- [x] Direct RDP güvenli bağlam (HTTPS) olmadan başlamıyor ve sebebini söylüyor. İlk gerçek
      kurulumda ortaya çıktı: geliştirme `localhost`'ta yapıldığı için görünmüyordu
- [x] README: fork'un upstream'den farkları ve Claude Opus 5 notu
- [x] Yayından önce dokümanlardan iç ağ adresi ve kullanıcı adı temizlendi

### Açık kalanlar

- [ ] Yazıcının birden fazla Windows sürümünde denenmesi. Varsayılanın kapalı olma sebebi bu
- [x] Direct RDP sekmesi ön yükleniyor. 2.9 portunda eklenti kendi sekme tipini
      aldığı için kendiliğinden çözülmüş; `preload` beyanı ve sekme kimliği
      2026-10-11'de teste bağlandı (`desktop-stream` için de)
- [ ] Jump host tünelinin gerçek bir jump host'la doğrulanması
- [ ] Uçtan uca gecikmenin fiziksel ölçümü
- [x] `npm run verify:dialect` — 2026-10-10, bkz. Faz 12
- [ ] Electron standalone'un fiilen çalıştırılması
- [ ] İmajlar yalnızca `linux/amd64`; ARM sunucu gerekirse çok mimarili derleme

---

## Faz 7 — Upstream 2.8.0

- [x] Upstream 2.8.0 birleştirildi (14 çakışma). Geri dönüş dalı:
      `backup/pre-upstream-2.8.0`. Migration'lar yine upstream'in geçmişi alınıp
      kolonlarımız tek migration olarak yeniden üretilerek çözüldü (sqlite `0021`,
      postgres `0025`, mysql `0024`)
- [x] Yayın: `yusufklncc/termix:2.8.0-rdp.1`, köprü içerik olarak değişmediği için
      aynı imaja `2.8.0-rdp.1` etiketi eklendi. Node tabanı 24 → 26 yükseldiği için
      bu sürümde bütün katmanlar yeniden üretildi; indirme/yükleme 875 MB
- [x] 3559 test geçiyor; lint, `schema:check` ve derleme temiz

### Bu birleştirmenin öğrettikleri

- **Upstream'in iç modülüne bağlanmak kırılıyor.** `rdp-direct-client`,
  Guacamole'ün pano modülünden `isFirefoxBrowser` alıyordu; upstream pano
  düzeltmesinde onu kaldırınca derleme kırıldı. Fonksiyon kendi modülümüze
  taşındı. Bir render yolu diğerinin içine uzanmamalı
- **`tsc --noEmit -p tsconfig.json` hiçbir şeyi kontrol etmiyor.** `tsconfig.json`
  bir çözüm dosyası (`"files": []`). Doğrusu `npm run type-check`. Yanlış komut
  yüzünden gizli kalmış 6 hata çıktı: `HostEditorData`'da 2.7.1 birleştirmesinden
  kalma **yinelenen `jumpHosts` anahtarı**, upstream'in `enableStream` bilmeden
  yazdığı `Host` nesneleri (alan artık isteğe bağlı), ve bir `Blob` tip uyuşmazlığı

---

## Faz 8 — Host bazlı VPN (A2 kuruldu)

Tasarım ve gerekçeler: [`docs/phase8-vpn-design.md`](docs/phase8-vpn-design.md)

- [x] Profil tablosu, şifreli geçit parolası, `/vpn/profiles` API
- [x] Kullanılan profilin silinmesi reddediliyor
- [x] `resolveHostGateway` — tek karar noktası, kapalı düşme; on çağrı yeri
- [x] RDP/VNC/Telnet için yerel dinleyici tüneli
- [x] Host editöründe seçici ve profil yöneticisi
- [x] Yolda iki sızma bulundu ve kapatıldı (çağrı yerlerinin kendi proxy
      üretimi, ve guacd'nin proxy ayarını hiç okumaması)
- [x] Referans sidecar — Faz 9 ile emekliye ayrıldı, bkz. tasarım notu. Yerel
      doğrulama: zincir çalışıyor, çakışan adres doğru makineye çıkıyor, hem
      uygulama hem sidecar tünel yokken kapalı düşüyor
- [x] Klasöre toplu uygulama (2026-09-27)
- [x] Tünellerin profil taşıması (2026-09-27; yolda bir sahiplik açığı da
      bulunup kapatıldı)
- [x] Gerçek FortiGate'e karşı doğrulama (2026-09-27): oturum tünelden gidiyor,
      tünel kapalıyken bağlanmıyor
- [x] Kapı erişilemezken sebep kullanıcıya ulaşıyor (2026-09-27): tünel
      açılırken geçit yoklanıyor, iki çağıran da sebebi geçiriyor

---

## Faz 9 — Yönetilen ağlar (`termix-netmgr`)

Tasarım: [`docs/phase9-managed-networks-design.md`](docs/phase9-managed-networks-design.md)

- [x] Profil başına bir ağ ad alanı tutan yardımcı konteyner
- [x] SOCKS5 kapısı profilin id'sinden türetiliyor, saklanmıyor — elle
      düzenlenmiş bir satır başkasının kapısına trafik gönderemesin diye
- [x] VPN parolası compose dosyasından Termix'in şifreli deposuna taşındı
- [x] Gerçek FortiGate'e karşı doğrulandı (2026-09-28)
- [x] Yalnızca çalıştırınca görülen beş arıza kapatıldı: `ip netns exec`'in
      /sys'i yeniden bağlaması, IPv4 forwarding kapalılığı, openconnect 9.01'in
      geçide yetmemesi, reddedilen parolanın dakikada dokuz kez denenip gerçek
      bir hesabı kilitlemesi, ve iki depo metodunun çözme konusunda anlaşamaması

## Faz 10 — Mesh sağlayıcılar (Tailscale, Netbird)

Tasarım: [`docs/phase10-tailscale-design.md`](docs/phase10-tailscale-design.md)

- [x] İkisi de hiçbir ayrıcalık istemiyor — NET_ADMIN yok, /dev/net/tun yok,
      ad alanı yok; her biri kendi ağ yığınını kurup önüne SOCKS5 koyuyor
- [x] Netbird gerçek self-hosted ağa karşı (2026-09-28)
- [x] Tailscale gerçek tailnet'e karşı (2026-10-10)
- [x] Mesh adları ağın kendi peer listesinden çözülüyor, DNS'ten değil
- [x] Peer kimliği `STATE_ROOT` altında — konteyner yenilenince setup key
      hakkı harcanmasın diye. Tailscale bilerek bunun dışında: `--state=mem:`
      ile her bağlantıda yeni düğüm, bu yüzden anahtarı **reusable** olmalı
- [ ] Mesh SOCKS'u exit node olmadan mesh dışı adreslere erişiyor mu
- [ ] Ölü peer'lar zamanla birikiyor mu
- [x] Tünel düştüğünde oturum kendini yeniden bağlıyor. Yeni kod gerekmedi:
      mekanizma `ssh-terminal`'da zaten vardı (8 deneme, 2→8 sn geri çekilme,
      scrollback korunuyor), yalnızca **Auto Reconnect** ayarı kapalıydı.
      Host Defaults'tan açıldı ve 2026-10-11'de gerçek bir Netbird tüneli
      kapatılıp açılarak doğrulandı

## Faz 11 — Upstream 2.9.x ve eklenti mimarisi

Notlar: [`docs/upstream-2.9-port-notes.md`](docs/upstream-2.9-port-notes.md)

- [x] 2.9.0 / 2.9.1 / 2.9.2 birleştirildi
- [x] VPN, Direct RDP ve stream çekirdekten çıkıp eklenti oldu
      (`vpn`, `rdp-direct`, `desktop-stream`); çekirdekte tek genişletme
      noktası kaldı: `host.gateway`
- [x] Host'un profili `ssh_data` kolonundan eklenti ayarlarına taşındı,
      açılışta çalışan bir migration ile
- [x] Porttan önce kaydedilmiş VPN kimlik bilgileri okunamaz kaldı
      (`field-crypto` kaydı eklentiyle birlikte gitti). Değer kurtarılamıyor;
      tespit edilip ne yapılacağını söyleyen bir hata veriliyor (2026-10-10)
- [x] Host dışa aktarımı profilin **adını** da taşıyor; id ile ad çeliştiğinde
      ad kazanıyor, ad hiç karşılık bulmazsa bağlantı reddediliyor (2026-10-10)
- [ ] Direct RDP kaydının oynatılması — `session-recording` biçime göre
      oynatıcı seçiyor ve bunun bir genişletme noktası yok
- [x] Direct RDP gerçek bir Windows makinesinde — 26.11.3'te Mac'ten denendi (2026-11-22)
- [ ] Desktop Stream gerçek bir yayıncıya karşı (port sonrası hiç denenmedi)

## Faz 12 — Depo ve CI

Kurulum: [`docs/jenkins-ci.md`](docs/jenkins-ci.md)

- [x] Ana depo kullanıcının kendi GitLab'ı; GitHub push mirror ile güncel
      tutuluyor (57 ref birebir doğrulandı)
- [x] İmajlar `registry.fatihk.tr`, registry yalnızca üyelere açık.
      Docker Hub emekli: `2.9.2-rdp.11`'e kadarını tutuyor, sonrasını almıyor
- [x] `scripts/publish-fork-images.sh` — kirli ağacı reddediyor, nginx
      şablonlarını imajın içinde `nginx -t` ile deniyor, tek manifest derliyor
- [x] Jenkins CI: her push'ta lint, prettier, type-check, build ve testler.
      İlk iki koşusunda iki gerçek hata buldu — on iki biçimlenmemiş dosya ve
      temiz bir klondan derlenemeyen bir yapı
- [x] Jenkins webhook'u çalışıyor (GitLab hook 4, `gitlab-webhook/post`).
      Ama sonradan eklenen hook 3 (`multibranch-webhook-trigger`) her itmede
      403 "No valid crumb" alıyor — silinmeli ya da düzeltilmeli
- [x] `main`'e itme artık **canlıya dağıtım** demek (Deploy aşaması,
      22f308b7): console'a `termix-deploy`, sağlıksızsa geri alıyor
- [ ] Dialect testleri CI'da değil — bilinçli karar (2026-10-10): şemaya
      dokunulduğunda elle koşturulacak, komutlar Faz 12 notlarında
- [x] Jenkins Checks iki kolda çalışıyor (2026-12-31), testlab'da 149 sn
- [ ] `npm ci` her koşuda sıfırdan 1198 paket kuruyor (~33 sn); önbellek
      kalıcı bir volume'e bağlanabilir

---

## Faz 13 — Upstream 26.10 ve eklentilerin depodan çıkışı

- [x] `26.10.0` ve `26.10.1` birleştirildi (2026-10-17). Upstream takvim
      sürümlendirmesine geçti; bizim etiketimiz artık `26.10.1-rdp.<n>`
- [x] Upstream 34 eklentisini ayrı depolara taşıyıp sha ile sabitlenmiş
      `.tmxplug` paketleri hâline getirdi; `plugins/` dizini onlarda yok
- [x] Bu fork beş eklentiyi ağaçta tutuyor (kullanıcı kararı): kendi üçümüz
      ve yamaladığımız `ssh-terminal` ile `session-recording`. Upstream'in
      yayınladığı `ssh-terminal@1.0.2`'de DNS hatası hâlâ duruyor, paketi
      olduğu gibi almak Netbird'ü isimle bağlanamaz hâle getirirdi
- [x] Upstream'in kaldırdığı parçalar geri kondu: `bundled-plugins.cjs`'te
      `workspace` kaynağı (onboarding taşıyarak), `build-plugins.cjs`'te
      derlemesi, `workspaces`'te `plugins/*`, lint'te eklenti kontrolleri,
      `check-test-locations`'ta `plugins/<id>/tests/`, ve silinen dört betik
- [x] SDK paketi `@termix/plugin-sdk` → `@termix-ssh/plugin-sdk` olarak
      yeniden adlandırıldı; beş eklentide 107 dosya çevrildi
- [x] 26.11.3'te çözüldü: `ssh-terminal` ağaçtan çıktı (upstream 1.5.0),
      `session-recording` 1.2.1'den yeniden alındı. Aşağısı tarihçe:
      yamaladığımız iki eklentinin kaynağı 2.9.2'de donmuş durumdaydı;
      upstream'in yeni sürümleriyle elle tazelenmesi gerekecek. **Bunun
      bedeli 26.10.1'de ödendi:** `ssh-terminal` artık var olmayan
      `useConfirmation`'ı import ediyordu, ön yüz modülü tarayıcıda hiç
      çalışmadı, host'a tıklamak hiçbir şey açmadı — backend "Running"
      görünürken. Düzeltildi (`useConfirm`, `retryLabel` kaldırıldı) ve
      `scripts/check-plugin-types.cjs` ile `npm run type-check`'e bağlandı:
      `tsc -b` kökte `plugins/`'e bakmıyordu, esbuild tip denetlemiyor,
      eklenti testleri de yalnızca import ettikleri dosyaları görüyor
- [x] İmaj derlemesi `plugins/` dizinini göremiyordu: upstream'in
      `.dockerignore`'u onu dışlıyor ve `npm ci`'ye manifest besleyen aşamayı
      kaldırmışlar. İkisi de geri kondu; yayın `26.10.1-rdp.22` ile çıktı

### Elle takip gerektiren pinler (2026-10-19'dan beri)

Üç Go ikilisini artık kendimiz derliyoruz, çünkü upstream'in yayın takvimi
Go yamalarını aylarca bekletiyordu. Bedeli: sürümleri kendiliğinden gelmiyor.

- [ ] `docker/Dockerfile` → `OPKSSH_VERSION`, `OPKSSH_X_CRYPTO/MOD/TEXT`
- [ ] `docker/net-manager/Dockerfile` → `NETBIRD_VERSION`, `TAILSCALE_VERSION`
- [ ] İkisinde de `FROM golang:<sürüm>` — stdlib bulguları doğrudan buna bağlı
- [ ] tailscale eskiden `:latest`'ti, yani kendiliğinden tazeleniyordu; artık
      pinli. Yeni sürümlerini ara sıra kontrol etmek lazım

### Kapatılamayanlar

- [ ] `netmgr` / `libxml2` CVE-2026-6653 (kritik, CVSS 9.8). Use-after-free,
      kötü niyetli XML ile servis dışı bırakma; erişim yolu ağ geçidinden
      gelen XML. **Karar: beklemek** (2026-10-19). Düzeltme Debian trixie'ye
      geldiğinde uygulanacak, o zamana kadar kabul ediliyor.

      Gerekçe, ölçülerek: düzeltilmiş libxml2 **var** — forky/unstable'da
      `2.15.4`. Ama **yeni SONAME** ile, `libxml2-16` paketi olarak
      (`libxml2.so.16`). İmajda XML ayrıştıran her şey eski SONAME'e bağlı:
      `libopenconnect.so.5`, `libxmlsec1.so.1`, `libxslt.so.1` → hepsi
      `libxml2.so.2`. forky'de eski SONAME'li amd64 paketi yok, yani yerine
      kurulacak bir şey yok. Kullanmak, openconnect + xmlsec + xslt'yi 2.15'e
      karşı yeniden derlemek demek; Debian bu geçişi bitirmemiş, trixie'yi
      2.12'den 2.9.14 tabanına geri çevirmelerinin sebebi de bu.

      Upstream yamasını 2.9.14'e geriye taşımak da cerrahi değil: 956 satır,
      `entities.c`/`SAX2.c`/`parser.c`'de entity işlemenin yeniden yazımı
      (2.11.0). Üstelik Debian'ın izleyicisine göre bu UAF, onların **kendi**
      CVE-2021-3541 geri taşımasıyla oluşmuş. Yamalı bir XML yığınının
      bakımını üstlenmiyoruz.

      Debian'ın kendi sınıflandırması: trixie için `<no-dsa> (Minor issue)`.
      Takip: `https://security-tracker.debian.org/tracker/CVE-2026-6653`

- [ ] `netmgr`'da kalan 22 bulgu: netbird ve tailscale'in **bağımlılık**
      sürümleri. **Denendi ve alınmadı** (2026-10-19), gerekçe ölçümle:

      - **8'i derlenmiyor.** `pion/stun`'un yeni sürümü `pion/transport`'u
        v3'ten v4'e taşımış; netbird'ün `client/internal/relay/relay.go`'su
        v3 arayüzünü uyguluyor (`CreateDialer` imzası). Pin meselesi değil,
        upstream'in portlaması gereken bir API kırılması. `gopacket`,
        `pion/dtls`, `pion/stun`, `cilium/ebpf` bu gruptan
      - **11'i derleniyor ama kanıt yetersiz.** `x/net 0.60` + `x/crypto
        0.57` + `grpc 1.83.2` temiz derleniyor. Kontrollü karşılaştırmada
        `client/netevents/sweep` yükseltilmiş ağaçta iki tam koşuda da
        düşüyor, değiştirilmemiş ağaçta iki koşuda da geçiyor. Ama tek
        başına çalıştırılınca yükseltilmiş ağaçta da 7/7 geçiyor — yani
        zamanlamaya duyarlı bir test, tam takım altında takılıyor.
        Bozulduğunun kesin kanıtı değil; **güvenli olduğunun da değil**, ve
        paket yoluna dokunmak için eşik bu
      - **5'i tailscale'in `x/net`'i.** netbird sonucundan sonra denenmedi

      Not: `x/crypto`'yu 0.56'ya pinlemek işe yaramıyor —
      `x/net@v0.60.0 requires golang.org/x/crypto@v0.57.0`. Ayrıca netbird'ün
      test takımı kararsız; tek koşuyla karşılaştırma yapılmamalı

- [ ] `rdp-bridge`'in 330 bulgusunun 260'ı FFmpeg (libavcodec/libavutil/
      libswscale/libswresample); hiçbirinin yayınlanmış düzeltmesi yok.
      **FFmpeg kalıyor** (karar: 2026-10-19).

      Akla gelen ilk soru "decode etmiyoruz, neden taşıyoruz" — cevap
      `WITH_FFMPEG`'in H.264 **pazarlığını** açan şey olması; sunucuya
      "H.264 konuşabiliyorum" diyebilmek için derlemede bir H.264
      sağlayıcısı gerekiyor. Kaldırmak doğrudan fork'un varlık sebebini
      kaldırır.

      `-DWITH_OPENH264=ON` ile sağlayıcıyı değiştirmek teorik olarak 260
      bulguyu ve ciddi bir imaj boyutunu götürürdü, ama denenmedi: ayrıca
      `-DWITH_DSP_FFMPEG=ON` sesin yeniden örneklemesini yapıyor
      (`rdpsnd_termix.c` kullanıyor), ve "H.264 hâlâ pazarlık ediliyor mu,
      NAL'lar geçiyor mu, ses çalışıyor mu" ancak gerçek bir Windows
      host'uyla doğrulanabilir. Bridge'in rozeti zaten Orta ve düzeltilebilir
      bulgusu 0 — yani bu iş riski değil sayıyı düşürürdü

### Canlıda bulunan, kapanmamış (2026-10-16/17)

- [x] **netmgr kapıları kimliksiz dinliyordu.** Kapı artık SOCKS5
      kullanıcı/şifre istiyor; iki taraf da şifreyi `NET_MANAGER_TOKEN`'dan
      HKDF ile türetiyor, kimse saklamıyor. Kimlik doğrulama `raiseTunnel`'dan
      **önce**: kimliksiz bağlantı artık tünel kaldırmıyor (`7265977b`)
- [x] "netmgr imajında kök sertifika deposu eksik" — **teşhis yanlıştı.**
      Ölçüm: `ca-certificates` ilk gününden beri kurulu, imajın içinde 150 kök
      var, `DigiCert_Global_Root_G2` dahil, ve openconnect'in kullandığı aynı
      GnuTLS ile `gnutls-cli` zinciri **doğruluyor** ("The certificate is
      trusted"). Sebep üretilemedi. Yapılan: hata okunur hale getirildi —
      openconnect'in doğrulama reddi artık kendi sebebini ve kabul edeceği
      pin'i taşıyor (`certificate-complaint.js`). Eskiden son söz "Failed to
      complete authentication"dı, yani şifre hatasıyla aynı
- [x] RDP'de asıl sebep ekrana taşındı. `tunnel.ts` çekirdeğin sebebini
      (`onUnreachable`) oturuma veriyor, oturum da bridge'in genel hatasını
      beklemeden `ERRR` ile bitiriyor. Ararken çıkan ikinci hata da düzeldi:
      düz bağlanma yolundaki socket'in `error` dinleyicisi yoktu, kapalı bir
      port backend'i uncaught exception ile düşürüyordu
- [x] Durum yoklaması VPN'li hostlarda VPN'den gidiyor. `host.gateway`
      servisine `isUp` eklendi: tünel ayaktaysa yoklama SOCKS5'ten geçiyor
      (`tcpPingThroughProxy`), değilse host **hiç** yoklanmıyor — kapıya
      bağlanmak tüneli kaldırırdı ve dot her 30 saniyede her tüneli ayakta
      tutardı. O durumda dot "offline" ama gerekçesiyle: entry'de
      `reason: hosts.status.gatewayDown`, tooltip "bu hostun çıktığı ağ bağlı
      değil" diyor. TİM hostlarında yoklama tekrar açılabilir
- [x] Aynı sızıntının çekirdek tarafı da kapandı: host'un **kendi** SOCKS5
      alanı kullanılıyorsa yoklama o proxy'den geçiyor. `useSocks5` bayrağı
      ucuz status satırına eklendi; yalnızca bayrağı olan host için satır
      sahibin anahtarıyla çözülüyor (`socks5Password` şifreli) ve zincir
      JSON'u ayrıştırılıyor. Satır çözülemiyorsa (sahibi oturumda değil)
      host **hiç** yoklanmıyor: `reason: hosts.status.gatewayUnreadable`
- [ ] "Çöken eklenti kalıcı kapanıyor (`enabled=false`)" — kodda üretilemedi.
      `enabled` diye kolon yok (`plugins.state`: enabled|disabled|blocked|
      failed), çöken eklenti `failed` yazılıyor ve `startablePluginIds`
      açılışta `failed`/`blocked`'ı yeniden deniyor. Elimde kanıt yok:
      hangi eklenti olduğu + `select id,state,last_error from plugins`
      satırı gerekiyor
- [x] Ararken bulunan gerçek hata: fork'un kendi eklentileri (`vpn`,
      `rdp-direct`, `desktop-stream`) `bundled-plugins.json`'da onboarding
      kaydı taşımıyordu. `initialPluginState` taze kurulumda yalnızca
      `recommended && !consent` olanı açıyor, gerisi `disabled` giriyor ve
      seçiciye de düşmüyor — yani sıfırdan kurulan bir Termix bu fork'un
      varlık sebebi olan üç eklentiyle **kapalı** açılıyordu. Üçü de
      eklendi, testle korunuyor (`session-recording` upstream'de de
      önerilmiyor, ona dokunulmadı)

## Faz 14 — Upstream 26.11.3 (dal `upgrade/26.11.3`)

Upstream eklenti arka uçlarını **ayrı süreçlere** (API 2) taşıdı, host
düzenleyiciyi ve listeyi layout eklentilerine, durum noktasını `host-status`
eklentisine. API 1 eklentisi artık hiç çalışmıyor; bizimkiler taşındı.

- [x] Eklenti süreci yalnızca manifestinde `env` olarak listelenen
      değişkenleri görüyor → `NET_MANAGER_*`, `RDP_BRIDGE_*` eklendi.
      Eklenmeseydi VPN ve Direct RDP **sessizce** ayarsız kalırdı
- [x] Süreç dışındaki `ctx.ssh.openTransport` akışı karşı taraf SSH selamı
      verene kadar hiçbir şey geçirmiyor → RDP hiç çalışmazdı (doğrudan
      bağlantı dahil). Çekirdek yaması: `raw: true`, yalnız `network:sockets`
      olan eklentiye (`src/backend/plugins/sandbox/bridge.ts`). **Upstream
      birleştirmelerinde bu dosyada çakışma beklenir**
- [x] Ön yüzler kısıtlı iframe'de çalışıyor (worker yalnız `blob:`, script
      `blob:` yok, tam ekran/pano okuma yok, başka site çerçevesi yok).
      Direct RDP ve desktop-stream için manifest alanı `pageFrontend` (fork
      SDK uzantısı), çekirdek onu **yalnız imajla gelen** eklentide dikkate
      alıyor (`frontend-isolation.ts`). VPN ve session-recording çerçevede
- [x] Servis çağrıları süreç sınırında Promise: VPN `describeFailure`
      "[object Promise]" yazacaktı → `await`
- [x] Durum noktası: `host-status` jump host'u olmayanı IP'den yokluyor →
      VPN/kendi proxy'si olan hostlar `probeTargets`'ta kendisini hop olarak
      gösterip `ctx.ssh.probe`'a yönlendiriliyor (`probe/gateway-probe.ts`).
      **Kayıp:** noktadaki "VPN kapalı" nedeni artık yok, sadece çevrimdışı
- [x] Layout'lar anahtarı kapalı protokolün girişine `null` gönderiyor →
      Direct RDP'nin ödünç RDP girişi her kayıtta siliniyordu. Sunucuda
      `foldBorrowedLogins` (`protocol-auth.ts`)
- [x] Direct RDP kaydı kendi klasörüne yazıp session-recording'e `read`
      ile veriyor (eklentiler birbirinin klasörünü açamıyor)
- [x] `ssh-terminal` ağaçtan çıktı: 1.5.0'da DNS hatası yalnız doğrudan
      bağlantıda reddediliyor, yamamızın yaptığı buydu
- [x] `session-recording` 1.2.1 yeniden vendor + düz metin yaması
- [x] İmaj profili `full` (kullanıcı kararı, 2026-11-22); kullanılmayan
      eklentiler yayından sonra ayıklanacak
- [x] Uçtan uca (yerel imaj, sahte RDP sunucusu): Direct RDP zinciri
      tarayıcı → eklenti süreci → köprü → eklentinin tünel dinleyicisi →
      çekirdeğin ham rotası → host çalışıyor; katlanmış RDP girişi
      kullanılıyor (`mstshash=winuser`); var olmayan VPN'e atanmış host
      doğrudan **aranmıyor**, hata metni doğru
- [x] Bulundu ve düzeltildi: Direct RDP/desktop-stream `trackSession`'ı hiç
      bırakmıyordu → host bir bağlantıdan sonra sonsuza dek "çevrimiçi"
- [x] VPN `sandbox.alwaysOn`: 26.11 boştaki eklenti sürecini 10 dk sonra
      durduruyor, VPN'in dakikalık kapı eşitlemesi de dururdu
- [x] `frame-plugins.test.tsx`'te 9 test bu makinede başarısız, CI'da değil:
      test `getUserInfo`'yu taklit etmiyor, jsdom'da istek `localhost:3000`'e
      gidiyor ve bu makinede orada başka bir projenin ön yüzü yanıt veriyor.
      Ağı olmayan `node:24` konteynerinde 15/15 geçiyor
- [x] Canlıda (`26.11.3-rdp.44`, 2026-11-22): Mac'ten Windows'a Direct RDP
      bağlandı, sorunsuz
- [x] Canlıda bulunup düzeltildi: Direct RDP'nin port/yazdırma/giriş
      alanları düzenleyicide yoktu (26.11 çekirdeği, kendi bölümü olan
      eklentinin manifest alanlarını host'ta çizmiyor) → tek "Direct RDP"
      bölümü, rdp-direct 1.1.1
- [x] Canlıda bulunup çözüldü: Pangolin çerezsiz çerçeve isteklerini 401'le
      kesiyordu → `/plugin-assets/*`, `/plugin-api/*`, `/plugin-ws/*` için
      kimlik doğrulamayı atlayan kurallar (öncelik 1-3)
- [x] Canlıda bulunup düzeltildi (`26.11.3-rdp.46`, kullanıcı doğruladı):
      "Prioritize H.264/AVC 444" açık bir Windows'ta pencere izleri, bloklar,
      koyu renkler. AVC444'ün ek (renk) görüntüsü tek H.264 dizisinin parçası
      ve köprü onu atıyordu → `AVCX` ile çözülüyor, çizilmiyor
- [x] Canlıda bulunup düzeltildi: sekme değiştirince Direct RDP/desktop-stream
      oturumu baştan açılıyordu (`getWsTarget` efekt bağımlılığı)
- [ ] Gerçek donanımda kalanlar: Direct RDP jump host ve VPN üzerinden,
      VPN arkasındaki host'un durum noktası, Direct RDP oturum kaydı,
      Desktop Stream alanlarının düzenleyicide görünmesi

---

## Hedef makine tarafı (kodla ilgisi yok)

Faz 2 veya 3'e geçmeden önce durumu sorulacak:

- [x] Windows `DWMFRAMEINTERVAL` — `15` → 47 fps, **`10` → 60 fps** ölçüldü.
      Microsoft yalnızca `15`'i belgeliyor; ayrıntı ve uyarılar
      [`docs/phase3-measurements.md`](docs/phase3-measurements.md)
- [x] GPO: `Prioritize H.264/AVC 444` **Enabled** — bu olmadan sunucu H.264'ü
      hiç kullanmıyor. Donanım encode **Not Configured** kalmalı: açıldığında
      bu makinede mstsc bile bağlanamadı
- [ ] GPO: RDP transport UDP+TCP (port 3391) — denenmedi
- [ ] Headless makinede sanal ekran (IddSampleDriver/VDD, dummy Xorg, headless Wayland)

---

## Değişmez kurallar (her fazda geçerli)

1. Mevcut guacd yolu bozulmayacak — silme, refactor, "temizleme" yok
2. Her yeni yol feature flag / host bazlı seçim arkasında, varsayılan Guacamole
3. Repo'nun mevcut kod stiline uy, yeni mimari icat etme
4. Şema değişikliği → üç DB için de migration
5. Electron standalone modu unutulmayacak
6. Yeni UI metni i18n anahtarı olarak, hard-code string yok
7. Conventional commit, küçük parçalar
8. Emin olunmayan yerde tahmin yok — sor

## Faz 15 — Upstream 26.12.2 (dal `upgrade/26.12.2`, 2026-12-30)

Bütün denetimler testlab'de (10.77.20.145) koştu, WSL'de değil.

- [x] 6 dosyada çakışma. Kalıcı farklar: `build-plugins.cjs` önce fork
      eklentilerini derler, sonra sabitlenmişleri paralel indirir;
      `ctx-probe.ts`'te önce upstream'in bağlı sunucu yoklaması, sonra bizim
      VPN/proxy yoklamamız; `host-feature-tabs.tsx`'te boş sekme gizli kalır
- [x] Bulundu ve düzeltildi (**rdp.46'da da vardı**): tarayıcıdan kapatılan
      Direct RDP/desktop-stream oturumu host'u "çevrimiçi" bırakıyordu.
      Çekirdek, soketin kimliğini eklentinin kapanış işleyicisinden önce iptal
      ediyordu (`no valid actor`) → soketlere de isteklerdeki 30 sn'lik pay
      (`sandbox/bridge.ts`). Upstream'in testindeki "hemen iptal" beklentisi
      buna göre değişti; **birleştirmede çakışabilir**
- [x] Bulundu ve düzeltildi: giriş betiği `/app/html`'deki 3.605 dosyanın
      sahibini gereksizce yeniden yazıyordu. ZFS üstündeki Docker'da her biri
      ~300 ms → yeni konteyner dakikalarca açılmıyordu, şimdi ~2 sn
- [x] Bulundu ve düzeltildi: `test:plugins` temiz kopyada rdp-direct'te
      düşüyordu (üretilen worker dosyası yok); Jenkins'in eski çalışma alanı
      bunu gizliyordu
- [x] Uçtan uca: temiz kurulum ve `26.11.3-rdp.46` verisinden yükseltme;
      host, girişler, eklenti ayarları birebir aynı. `KILL` yetkisi olmayan
      eski compose ile de çalışıyor, yalnız kapanış ~6 sn
- [x] Tarayıcıda: ilk kurulum, host düzenleyici (Direct RDP, VPN), VPN sayfası
- [ ] Gerçek donanımda denenmedi: Windows'a Direct RDP, gerçek VPN
- [ ] Görsel: düzenleyicide VPN satırı öbür satırlardan biraz solda başlıyor

## Faz 16 — H.264'süz hostlarda hız (dal `feat/rdp-fallback-speed`, 2026-12-30)

TİM sunucularının (Server 2016 dönemi, GFX 10.2) hiçbiri H.264 göndermiyor ve
politikayı açmak istenmiyor: ekran kartsız sunucu H.264'ü kendi CPU'suyla üretir.

- [x] Her ClearCodec güncellemesi iki kez gidiyordu → yalnız kare sonunda
- [x] Köprü tarayıcı ekranının kopyasını tutuyor, yalnız değişen karolar gidiyor
- [x] `CPYR`: sunucunun kopyalama komutu tarayıcıda uygulanıyor
- [x] 50 ms sınırı → 16 ms, `FACK` ile gerçek geri basınç (`BRIDGE_FLUSH_MS`)
- [x] Bölge çözme paralel, çizim sırası sabit
- [x] Bildirim yumuşadı, "Don't show again"
- [x] Ölçüm: `docker/freerdp-bridge/test/fallback-test.c` (1080p, yapay sahne):
      kopyalı kaydırma 5,7 MB → 0,6 MB ve 18 → 5 ms; tam yenilenen kaydırma
      19 → 10,7 MB ve 61 → ~21 ms; pencere taşıma 980 → 235 KB; değişmeyen
      yenileme 2,2 MB → 0. Gerçek xrdp'de görüntü doğru, aynı hızda veri aynı,
      16 ms'de 1,5 kat veri karşılığı daha çok kare
- [x] Gerçek Windows (TİM sunucusu, `26.12.2-rdp.48`, 2014x1250): sunucu
      kopyalama komutu gönderiyor, 236'nın 236'sı iletildi; bekleyen gönderim
      yok; tarayıcıya 6,3 MB (sunucudan gelen 3,5 MB). Kullanıcı: iz yok,
      pencere gezdirme "tam smooth değil ama fena değil". En yoğun 5 saniyede
      saniyede ~22 kopya geldi → kalan sınır büyük olasılıkla sunucunun kendi
      kare hızı (Windows RDP varsayılanı en çok 30)
- [x] Bir karenin taşıması ve açığa çıkan şeridi tarayıcıda tek seferde
      çiziliyor (`FEND`). Chromium'da ölçüldü: sürükleme sırasında arkada eski
      iz görülen örnekler ~%14 → 0
- [x] Köprü logu H.264'süz güncelleme hızını ve hareket sırasındaki en uzun
      boşluğu yazıyor (`updates/s without H.264`)
- [x] Gerçek Windows, `26.12.2-rdp.49`: kesintisiz pencere gezdirmede sunucu
      15 sn boyunca saniyede 30-31 güncelleme gönderdi, köprüde bekleyen yok.
      Yani sınır Windows'un RDP'deki 30 fps tavanı; ötesi için hedefte
      `DWMFRAMEINTERVAL` gerekir (kullanıcı bu sunucularda istemiyor)
- [x] Mentör önerisi (2026-12-31), ölçülerek: taşımanın açtığı şerit saat
      yüzünden beklerken kare bitirilmiyor (hızlı büyük hareketlerde 40'ta 27,
      kaydırmada 89'da 5 → 0); kopyalanan alan "büyük güncelleme" sayılmıyor;
      saat gönderimin başından işliyor; `FACK` çizimden sonra, köprü logu
      tarayıcının çizim hızını ve gecikmesini yazıyor (`browser painted`)
- Yapılmadı: fareyi `requestAnimationFrame` ile birleştirmek (tarayıcı zaten
  kare başına bir olay veriyor: 180 Hz ekranda saniyede tam 180);
  `BRIDGE_GFX_SUSPEND_ACK` ve hareket hâlinde kayıplı kare (sunucu 30 fps
  tavanında, bekleyen veri yok)
- [x] `rdp.50` gerilemesi (kullanıcı fark etti): `FACK` çizimden sonra gelince
      köprü tarayıcıyı "geride" sayıp kopyaları bırakıyor, bütün pencereyi
      resim olarak yolluyordu → ~10 Mbit hatta 30 yerine 8 kare/sn. Kopya artık
      hiç bırakılmıyor. Test düzeneği bunu ancak Termix'in sınırsız tamponu
      taklit edilince üretti (`--slow-link 10000`: 6,4 → 23,7 kare/sn)
- [x] Oturum kaydı eklentisi kapalıyken Direct RDP hiç açılmıyordu
- Kullanıcının tarayıcısı ile Termix arası ~10 Mbit ölçüldü; Termix'in kendisi
  80 MB/sn'den fazla taşıyor (1-2 ms). Hattın nerede daraldığı bilinmiyor
- [x] `26.12.2-rdp.51`, gerçek Windows, kullanıcı: "baya iyi olmuş". Kesintisiz
      gezdirmede sunucu 30,8 güncelleme/sn, tarayıcı 30,0 kare/sn çizdi (rdp.50:
      8), kopyaların hepsi iletildi. Çizim gecikmesi bir oturumda ~60 ms,
      sonrakinde 5-17 ms: hattın hızı oturumdan oturuma değişiyor

## Faz 17 — Oturum rahatlığı (dal `feat/rdp-session-comfort`, 2026-12-31)

- [x] Çözünürlük pencereyi izliyor (`SIZE`, RDP display control). Gerçek xrdp'de
      14 boyut değişiminin hepsinde ekran piksel piksel aynı; sürükleme tek istek
- [x] Yol üstünde bulunan hata: sunucu grafik kanalını yeniden açınca köprü
      kendi işleyicisini kendine zincirleyip sonsuz döngüye giriyordu
- [x] Sertifika ilk bağlantıda saklanıyor, değişirse parola gitmeden duruyor
- [x] Kopan oturum kendiliğinden bağlanıyor (`LOST`), reddedilen bağlanmıyor
- [ ] Gerçek Windows'ta denenmedi; H.264 hostta boyut değişimi yalnız birim
      testiyle doğrulandı (test tarayıcısında H.264 çözücüsü yok)
- [x] Dosya kopyala-yapıştır, iki yönde (`FLST`/`FGET`, `FOFR`/`FASK`); host
      ayarı `enableFileClipboard`, varsayılan açık; oturum kaydına yazılmıyor.
      FreeRDP sunucu kütüphanesiyle yazılmış deneme sunucusunda ve gerçek
      tarayıcı koduyla denendi: 1,5 MB ve 3 MB dosyaların özeti aynı, klasör zip
- [x] Uzakta dosya kopyalayıp sekmeye tıklayınca eski yerel metin uzak panonun
      üstüne yazılıyordu; artık aynı metin ikinci kez gönderilmiyor
- [ ] Windows Gezgini ile dosya aktarımı denenmedi

## Faz 18 — Panoda resim ve klasör (dal `feat/rdp-clipboard-images`, 2026-12-31)

- [x] Kullanıcı Windows'ta denedi: kopyaladığı dosya uzakta sağ tık menüsünde
      yoktu. Tarayıcı dosyayı yalnız `Ctrl+V` ile veriyor → sağ tıkta ipucu
- [x] Resim iki yönde (`CF_DIB`), klasör gönderme, Mac'te `Cmd+V`
- [x] Dosya kopyalama kapalıysa sekme bunu söylüyor (`FCAP`)
- [x] Deneme sunucusunda 2014x1250 resim piksel piksel aynı; gerçek xrdp
      masaüstünde resim ve dosya iki yönde doğru. xrdp klasör desteklemiyor
- [x] Gerçek Windows: kullanıcı dosya kopyalamanın çalıştığını doğruladı (`rdp.53`)
- [ ] Mac'te gerçek kullanım denenmedi

## Faz 19 — Kayıtlar kayboluyordu (dal `fix/recording-lost-when-idle`, 2026-12-31)

- [x] Terminalde ~10 dk yazılmayınca çekirdek kayıt eklentisini "boşta" sayıp
      durduruyor, oturumun kalanı ve bitişi kayboluyordu. Kayıt açıkken eklenti
      artık ayakta kalıyor (`keepAwake`). testlab'da üretildi ve düzeldi
- [ ] Canlıda 1-27 Aralık arası 24 kaydın hiçbirinin dosyası yok; düzgün biten
      11 sn'lik kaydın da. Boşta durma bunu tek başına açıklamıyor. O tarihte
      26.11.3 çalışıyordu, 26.12.2'de dosya oluşuyor. Yayından sonra canlıda bak
- [ ] SSH hostlarının 46'sından 29'unun anahtarı kayıtlı değil → metrik yok
