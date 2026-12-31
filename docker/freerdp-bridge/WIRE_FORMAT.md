# Termix RDP bridge — wire format

Köprü ile Termix backend'i arasındaki ikili protokol. Termix bu çerçeveleri
çözmeden tarayıcıya aktarır; yani aynı format tarayıcıya kadar gider.

Bütün sayısal alanlar **little-endian**.

## Çerçeve

```
+--------+--------+-------------------+
| magic  | length | payload           |
| 4 byte | u32    | <length> byte     |
+--------+--------+-------------------+
```

`magic` 4 baytlık ASCII. `length` yalnızca payload'ı sayar, başlığı saymaz.

## Köprü → Termix → tarayıcı

| Magic  | Payload                                                      | Açıklama                                                   |
| ------ | ------------------------------------------------------------ | ---------------------------------------------------------- |
| `HELO` | `u32 width`, `u32 height`                                    | Oturum açıldı, masaüstü boyutu                             |
| `SURF` | `u16 surfaceId`, `u16 width`, `u16 height`, `u8 pixelFormat` | Yüzey oluşturuldu                                          |
| `DELS` | `u16 surfaceId`                                              | Yüzey silindi                                              |
| `SMAP` | `u16 surfaceId`, `u32 originX`, `u32 originY`                | Yüzey çıktıya bağlandı                                     |
| `FBEG` | `u32 frameId`                                                | Kare başlangıcı                                            |
| `FEND` | `u32 frameId`                                                | Kare sonu — tarayıcı burada `FACK` gönderir                |
| `AVCF` | aşağıya bak                                                  | **AVC420 H.264 karesi**                                    |
| `AVCX` | `AVCF` ile aynı                                              | Çözülecek ama **çizilmeyecek** H.264 karesi                |
| `CURS` | aşağıya bak                                                  | İmleç şekli                                                |
| `CURD` | boş                                                          | Varsayılan imlece dön                                      |
| `CLIP` | UTF-8 metin                                                  | Pano — **çift yönlü**                                      |
| `FLST` | aşağıya bak                                                  | Uzakta kopyalanan dosyaların listesi                       |
| `FGOT` | `u32 streamId`, `u8 ok`, veri                                | `FGET` yanıtı                                              |
| `FASK` | aşağıya bak                                                  | Sunucu, sunulan bir dosyanın parçasını istiyor             |
| `FCAP` | `u8`                                                         | Dosya panosu kullanılabilir mi (host ayarı ve sunucu izni) |
| `CIMG` | `u32 boyut`, zlib                                            | Uzakta kopyalanan resim (DIB)                              |
| `IASK` | boş                                                          | Sunucu, sunulan resmi yapıştırıyor                         |
| `RECT` | aşağıya bak                                                  | Decode edilmiş ham bölge (H.264 olmayan)                   |
| `RECW` | aşağıya bak                                                  | Aynı bölge, WebP olarak                                    |
| `CPYR` | aşağıya bak                                                  | Ekrandaki pikselleri taşı                                  |
| `WARN` | ASCII kod                                                    | Oturumu öldürmeyen uyarı                                   |
| `CERT` | UTF-8 JSON                                                   | Sunucunun gösterdiği sertifika                             |
| `LOST` | boş                                                          | Ardından gelen `ERRR` yeniden denemeye değer               |
| `ERRR` | UTF-8 metin                                                  | Hata                                                       |
| `BYE ` | `u32 reason`                                                 | Oturum kapandı                                             |

### `AVCF` payload'ı

```
u16 surfaceId
u16 left, u16 top, u16 right, u16 bottom     -- hedef bölge
u16 numRects
numRects × { u16 left, u16 top, u16 right, u16 bottom }   -- bu karenin güncellediği bölgeler
<kalan bayt>  -- dokunulmamış H.264 (AVC420) bitstream
```

H.264 verisi FreeRDP'nin `RDPGFX_AVC420_BITMAP_STREAM.data` alanından olduğu gibi
kopyalanır. Köprüde decode veya yeniden encode **yoktur** — Faz 3'ün bütün amacı bu.

### `AVCX` — AVC444'ün ek (renk) görüntüsü

AVC444 bir kareyi iki görüntüyle taşır: 4:2:0 bir ana görüntü (luma) ve 4:4:4'ü
tamamlayan ek renk görüntüsü (chroma). Tarayıcı çözücüleri 4:4:4 göstermediği
için ekrana yalnızca ana görüntü çizilir. Ama ikisi **tek bir H.264 dizisidir**:
FreeRDP ikisini aynı çözücüye sırayla verir (önce ana, sonra ek) ve bir ana
görüntü bir ek görüntüye referans verebilir. Ek görüntüleri atmak bu zinciri
kırar; ek görüntü gönderen bir sunucuda pencere izleri, bloklar ve renk kaymaları
çıkar (2026-11, 660 güncellemede 60 ek görüntü gönderen bir Windows'ta ölçüldü).

Bu yüzden ek görüntü `AVCX` olarak, `AVCF` ile aynı yükle gelir. Tarayıcı onu
aynı çözücüye verir ve çıkan resmi **çizmeden** atar. Sıra FreeRDP'ninkiyle
aynıdır: `LC=0`'da önce `AVCF` (ana), hemen ardından `AVCX` (ek); `LC=2`'de
yalnızca `AVCX`.

### `FEND` — ve ne zaman gösterilir

Tarayıcı `RECT`, `RECW` ve `CPYR`'yi geldikçe değil, `FEND` gelince **hep
birden** çizer: sürüklenen bir pencere bir taşıma ve arkasında açılan şerittir,
ayrı çizilirse şerit bir an eski hâliyle görünür. Bu yüzden köprü sunucunun
karesi dışında gönderdiği bölgelerin ardından da bir `FEND` yollar (en üst biti
1). `FEND`'siz kalan bölge 32 ms sonra yine de çizilir. Taşımanın açtığı şerit
saat yüzünden bekliyorsa sunucunun `FEND`'i hiç iletilmez; kareyi, şeridi
gönderen `FEND` bitirir.

`FACK` kare **çizildikten sonra** gider. Köprü bundan tarayıcının gerçek çizim
hızını ve gecikmesini loga yazar (`browser painted … frames/s`).

## Tarayıcı → Termix → köprü

| Magic  | Payload                       | Açıklama                                                    |
| ------ | ----------------------------- | ----------------------------------------------------------- |
| `CONN` | UTF-8 JSON                    | Bağlantı isteği (yalnızca Termix gönderir, tarayıcı değil)  |
| `KEYE` | `u16 flags`, `u16 code`       | Klavye — RDP scan code                                      |
| `UNIC` | `u16 flags`, `u16 code`       | Unicode klavye olayı                                        |
| `MOUS` | `u16 flags`, `u16 x`, `u16 y` | Fare                                                        |
| `EMOU` | `u16 flags`, `u16 x`, `u16 y` | Genişletilmiş fare (yan tuşlar)                             |
| `FACK` | `u32 frameId`                 | Kare onayı — akış kontrolü                                  |
| `SIZE` | `u16 width`, `u16 height`     | Masaüstü bu boyutta olsun; sunucu kabul ederse `HELO` gelir |
| `FOFR` | aşağıya bak                   | Bu dosyalar uzakta yapıştırılabilir                         |
| `FDAT` | `u32 streamId`, `u8 ok`, veri | `FASK` yanıtı                                               |
| `FGET` | aşağıya bak                   | Uzaktaki dosyanın bir parçasını iste                        |
| `FREL` | `u32 listId`                  | Bu listeyle işim bitti                                      |
| `IOFR` | boş                           | Uzakta yapıştırılabilecek bir resim var                     |
| `IDAT` | `u32 boyut`, zlib; ya da boş  | `IASK` yanıtı (DIB); boşsa resim yok                        |

### `CONN` JSON'u

```json
{
  "host": "10.0.0.5",
  "port": 3389,
  "username": "Administrator",
  "password": "...",
  "domain": "",
  "width": 1920,
  "height": 1080,
  "certFingerprint": "",
  "security": "any",
  "copyRects": true,
  "fileClipboard": true
}
```

`certFingerprint`, bu sunucudan beklenen sertifikanın SHA-256'sıdır (hex). Boşsa
ilk kez görülüyordur ve kabul edilir. Farklı çıkarsa köprü kimlik bilgilerini
göndermeden keser. Her iki durumda da `CERT` gelir: `{"fingerprint", "expected",
"accepted", "subject", "issuer"}`. Parmak izini saklamak Termix'in işidir.

`HELO` oturum sırasında yeniden gelebilir: masaüstünün boyutu değişmiştir. Aynı
boyutla iki kez gelmesi de olağandır.

`copyRects`, tarayıcının `CPYR` bildiğini söyler. Yoksa köprü onu hiç göndermez:
çerçeveyi atlayan bir tarayıcı o andan sonra yanlış ekran gösterirdi.

Kimlik bilgileri yalnızca Termix backend'inden köprüye gider; tarayıcı bunları
hiç görmez.

### `CURS` payload'ı

```
u16 width
u16 height
u16 hotspotX
u16 hotspotY
BGRA piksel verisi   (width * height * 4 bayt)
```

`width` ve `height` sıfırsa imleç gizlenir; piksel verisi gelmez.

Uzak imleç videonun içine gömülmüyor, ayrı bir güncelleme olarak geliyor.
Çizilmezse masaüstünün "burada ne yapılabilir" bilgisini veren bütün şekiller
kaybolur: pencere kenarındaki boyutlandırma oku, metin I-beam'i, bekleme
imleci. Tıklamalar doğru yere gitmeye devam ettiği için bu, pencere
kenarlarının çalışmadığı izlenimi yaratır.

Tarayıcı bunu canvas'a sprite olarak değil **CSS `cursor`** olarak uyguluyor:
böylece imleç akışın değil farenin hızında hareket eder, kare hızı ne olursa
olsun tepkisel kalır.

## Neden `FACK`

RDP sunucusu GFX karelerini onaylanmasını bekler. Onay göndermezsek sunucu
akışı yavaşlatır. Tarayıcı decode ettiği kareyi onayladığında Termix bunu
köprüye geçirir, köprü de RDP sunucusuna `RDPGFX_FRAME_ACKNOWLEDGE` yollar.
Bu aynı zamanda doğal bir geri basınç mekanizması: tarayıcı yetişemezse
onaylar gecikir ve sunucu kendiliğinden yavaşlar.

Yukarısı niyetti; gerçekte sunucunun karelerini FreeRDP'nin kendisi onaylıyor ve
bu kareler için gelen `FACK` köprüde kullanılmıyor. Geri basınç **bölge
gönderiminde** çalışıyor: köprü her büyük gönderimin ardından en üst biti 1 olan
kendi `FEND`'ini yolluyor, tarayıcı onu da onaylıyor. Yanıtsız gönderim sayısı
3'e ulaşınca köprü bekletiyor; bekleyen değişiklikler birleşiyor, yani yavaş
hatta her ara durum gecikerek değil, daha az sayıda ama güncel durum gidiyor.
500 ms içinde yanıt gelmezse beklemeden devam ediyor.

## `CLIP` — pano

Tek mesaj, iki yön. Payload düz **UTF-8 metin**, sonlandırıcı yok.

- **Köprü → tarayıcı:** uzak tarafta bir şey kopyalandı.
- **Tarayıcı → köprü:** yerel panodaki metin. Köprü bunu saklar ve sunucuya
  yalnızca "metnim var" duyurusu yapar.

RDP pano içeriğini itmez. Kopyalayan taraf hangi formatlara sahip olduğunu
duyurur, karşı taraf **bir şey yapıştırıldığında** baytları ister. Yani her
yön iki tur:

```
uzakta kopyala   → ServerFormatList        → CF_UNICODETEXT iste
                 → ServerFormatDataResponse → CLIP (tarayıcıya)

tarayıcıda kopyala → CLIP (köprüye)         → CF_UNICODETEXT duyur
                   → ServerFormatDataRequest → metni yanıtla
```

`CF_UNICODETEXT` UTF-16'dır; dönüşüm köprüde yapılır, tarayıcı hep UTF-8 görür.

Üst sınır 2 MB. Dosya ve görsel **kapsam dışı** — onlar CLIPRDR'ın file
contents protokolünü gerektiriyor, daha büyük bir tampon değil.

Tarayıcı tarafında bir kısıt var: bir sayfa panoyu yalnızca odaktayken ve izinle
okuyabilir, ve "kullanıcı kopyaladı" diyen bir olay yok. Bu yüzden yerel pano
oturuma **tıklandığında** okunur — yapıştırmadan hemen önceki an. Firefox'ta
okuma atlanır; izin modeli sormak yerine hata veriyor. Mevcut guacd yolu da
aynı şeyi yapıyor.

## `FLST`, `FOFR` … — dosya panosu

Pano dosyanın kendisini değil adını ve boyutunu taşır; içeriği yapıştıran taraf
parça parça ister. Yalnızca `CONN`'da `"fileClipboard": true` varsa açıktır.

```
FLST  u32 listId, u32 count, count × { u32 sizeLow, u32 sizeHigh, u8 flags, u16 nameLen, ad (UTF-8) }
      flags: 1 = klasör, 2 = boyut biliniyor. count = 0: taşınamayan bir şey kopyalandı (ör. resim)
FGET  u32 streamId, u32 listId, u32 index, u32 posLow, u32 posHigh, u32 length   (length 0 = boyutu sor)
FOFR  u32 offerId, u32 count, count × { u32 sizeLow, u32 sizeHigh, u16 nameLen, ad (UTF-8) }
FASK  u32 streamId, u32 offerId, u32 index, u32 posLow, u32 posHigh, u32 length   (length 0 = boyutu sor)
```

Boyut yanıtı 8 bayt, little-endian. Sunucu destekliyorsa köprü listeyi sunucuda
kilitler (`CB_LOCK_CLIPDATA`): tarayıcı bir dosyayı indirirken uzakta başka bir
şey kopyalanabilir. `FREL` kilidi açar.

`FOFR`'da adı `\` ile biten girdi klasördür; içindekilerden önce gelir.

Resim `CF_DIB`'dir: dosya başlığı olmayan BMP. Ham olduğu için zlib ile sıkışır.
Buradan giden resim ancak sunucu yapıştırınca aktarılır. `CONN`'da
`"imageClipboard": true` gerekir.

`FLST`, `FGOT`, `FASK` ve `CIMG` oturum kaydına **yazılmaz**.

## `RECT` — H.264 göndermeyen sunucular için

```
u16 surfaceId
u16 left, u16 top
u16 width, u16 height
RGBA piksel verisi   (width * height * 4 bayt)
```

## `PRNJ` — uzak masaüstünde yazdırılan belge

```
u32 jobId
u32 flag              0 = başlangıç, 1 = veri, 2 = bitiş
payload               başlangıçta dosya adı (UTF-8), veride PDF baytları,
                      bitişte boş
```

Parçalı, çünkü bir belge çoğu zaman tek bir wire çerçevesinden büyük. Tarayıcı
parçaları birleştiriyor ve yalnızca iş kapandığında kullanıcıya sunuyor: yarım
bir PDF daha küçük bir PDF değil, çapraz referans tablosu sonda olduğu için
hiçbir işe yaramaz.

FreeRDP yazdırmayı bir sürücü eklentisiyle yönlendiriyor ve kendi gönderdiği
eklenti işi CUPS'a veriyor — yani istemciyi çalıştıran makinedeki bir kuyruğa,
kâğıda bağlı. Bu bağlantının yanlış ucu: yazdır'a basan kişi bir tarayıcıda ve
geri istediği şey bir dosya. `libprinter-client-termix.so` tek bir yazıcı
duyuruyor ve işi kuyruğa değil köprüye veriyor.

Gelen şey **PostScript**, çünkü yazıcı Windows'a bir PostScript sürücüsünün
adıyla ("MS Publisher Imagesetter") duyuruluyor ve Windows konuştuğunu
sandığı şeye göre render ediyor. Aynı numarayı FreeRDP'nin kendi CUPS
backend'i de, ondan önce Guacamole da kullanıyor. Alternatifi XPS olurdu ve
onu bu tarafta okumak .NET gerektirirdi.

PostScript'i tarayıcıda açabilecek bir şey olmadığı için köprü işi toplayıp
kapanışta ghostscript'e veriyor. Toplayarak, çünkü dönüşümün ihtiyacı bu: PDF
sondan başa yazılıyor, yani iş bitmeden gönderilecek bir şey yok. ghostscript
ayrı bir süreç olarak çalıştırılıyor — kendi lisansı olan büyük bir program ve
oradaki bir çökme oturuma değil yalnızca o yazdırma işine mal olmalı.

Yazdırmayı host açıyor — host editöründe **RDP → Render Engine → Printing**,
yalnızca Direct H.264 seçiliyken görünür. `CONN` isteğindeki `printer` alanı
onu taşıyor. `BRIDGE_PRINTER` hâlâ geçerli ama artık bir ezme: bütün köprüyü
yazdırma işinden çıkarmak, her host'u tek tek düzenlemeyi gerektirmesin diye.

Varsayılan kapalı. Bu çekingenlik
değil: yazdırma `rdpdr` üzerinden gidiyor ve rdpdr bir oturum için isteğe bağlı
değil. Cihazı yüklenemezse FreeRDP post-connect'te düşüyor ve **tüm bağlantı**
onunla gidiyor — yani çalışmayan bir yazıcının bedeli yazıcı değil, kimsenin
ulaşamadığı bir masaüstü. Birden fazla Windows sürümünde doğrulanana kadar bu
risk her oturumun önünde değil bir anahtarın arkasında duruyor.

## `SNDA` — uzak ses

```
u32 sampleRate
u16 channels
u16 bitsPerSample     (her zaman 16)
PCM verisi            (imzalı little-endian)
```

Format her parçanın önünde. Sekiz bayta mal oluyor, karşılığında iki şey
veriyor: kaçırılabilecek ayrı bir duyuru olmadan kendini yapılandırabilen bir
tarayıcı, ve yıllar sonra hâlâ sesini nasıl çalacağını bilen bir kayıt.

FreeRDP uzak sesi bir cihaz eklentisiyle veriyor — alsa, pulse, oss — ve
hepsi bir ses kartı açıyor. Köprünün ses kartı yok ve olmasını da istemiyoruz:
ses birkaç sıçrama ötedeki tarayıcıya ait. O yüzden
`librdpsnd-client-termix.so` bir cihazın yaptığı her şeyi yapıyor, son adım
hariç — örnekleri donanıma değil köprüye veriyor.

Yalnızca 16 bit lineer PCM kabul ediliyor. FreeRDP'nin DSP'si ffmpeg ile
derlendiği için sunucunun AAC veya ADPCM önerdiği durumda dönüşüm zaten
girişte yapılıyor; sıkıştırılmış formatı anlıyormuş gibi yapmak, tarayıcıya
hiç haberdar edilmediği bir formatı çözdürmek olurdu.

`BRIDGE_AUDIO=0` kanalı hiç istemez.

## `RECW` — WebP'ye encode edilmiş `RECT`

Başlık `RECT` ile birebir aynı; farkı, başlığın ardındaki baytların bir WebP
dosyası olması. Tarayıcı onu `createImageBitmap` ile kendi çözüyor — bu yolun
tamamında piksel başına tek bir JavaScript işi kalmıyor, çözme de worker
thread'inin dışında oluyor.

Format seçimi ölçümle yapıldı. Gerçek bir oturumun bir dakikası, 993 MB bölge:

| Yöntem            | Oran | Süre (bölge başına) |
| ----------------- | ---- | ------------------- |
| deflate level 1   | 2.5x | 0.75 ms             |
| deflate level 6   | 2.7x | 2.06 ms             |
| PNG               | 3.2x | 4.32 ms             |
| WebP lossless m=0 | 4.3x | 0.63 ms             |

WebP lossless bir takas değil: hepsinden iyi sıkıştırıyor ve yerini aldığı
deflate'ten daha ucuz. Sebebi, kestiricilerinin resim için tasarlanmış olması;
deflate ise metin olmayan bir veride tekrar eden bayt dizileri arıyor.

Kayıplı/kayıpsız kararı bölge bazında ve içeriğe bakarak veriliyor. Metni lossy
encode etmek, bir uzak masaüstünü uzak masaüstü gibi gösteren şeyin ta kendisi —
ama masaüstünün çoğu metin değil, ve baytlar da metinde değil. Duvar kağıdı, bir
fotoğraf, sunucunun encode etmemeye karar verdiği bir video karesi: megabaytlar
oraya gidiyor ve lossy'nin kimsenin göremeyeceği tek yer de orası.

Ayırt edici sinyal, bir örneklemin kaç ayrı renk taşıdığı. Bir pencere, bir menü,
bir sayfa metin: birkaç düz dolgu artı kenarlarının yumuşatıldığı tonlar, yani
piksellerin küçük bir kısmı ayrı. Bir fotoğraf: neredeyse hepsi. Eşik bilerek
güvenli tarafa uzak — bir resme arayüz demek yalnızca bayta mal olur, metne resim
demek bu yolun taşımak için var olduğu şeye.

`BRIDGE_RECT_QUALITY` her bölgeyi zorla lossy yapar; `BRIDGE_RECT_LOSSLESS=1`
kararı tamamen kapatır.

WebP'nin reddettiği bölge, ham olarak `RECT` ile gidiyor. Yani iki magic'i de
beklemek gerekiyor.

Kanal sırası `CURS`'ten farklı ve bilerek öyle: `RECT` doğrudan bir `ImageData`
olarak sarılıyor, kopyalanmadan. Kanalları tarayıcıda çevirmek tam ekran bir
güncellemede dört milyon yazma demekti — hem de boyamayı da yapan worker'da.
Dönüşümü köprü, FreeRDP'nin optimize edilmiş dönüştürücüsüyle yapıyor.

Bir Windows host'u H.264'ü ancak "Prioritize H.264/AVC 444" politikası açıkken
sunuyor. Açık değilse masaüstünün tamamı ClearCodec ve progressive ile
çiziliyor; yalnızca H.264 taşıyan bir pass-through böyle bir oturumda **siyah
ekran** gösterir — üstelik bağlantı, girdi ve pano çalışıyorken.

Bu yüzden H.264 olmayan komutlar GDI'ye decode ettiriliyor ve **değişen** bölge
WebP olarak gönderiliyor. H.264 GDI'ye hiç uğramıyor.

Değişen, GDI'nin "dokundum" dediği yer değil: köprü tarayıcının ekranında ne
olduğunun bir kopyasını tutuyor, dokunulan bölgeyi 32 piksellik karolar hâlinde
onunla karşılaştırıyor ve yalnızca farklı karoları yolluyor. Tarayıcının kendisi
H.264 çizdiği bir oturumda bu kopya geçerli olmaz (köprüde o pikseller yok), o
yüzden orada karşılaştırma ve `CPYR` kapalı.

Bölgeler yalnızca kare sonunda gönderiliyor. 2026-12'ye kadar her ClearCodec
komutu bir de kendi dikdörtgeniyle hemen gidiyordu, yani her şey iki kez.

## `CPYR` — ekrandaki pikselleri taşı

```
u16 sourceX, u16 sourceY
u16 width, u16 height
u16 targetX, u16 targetY
```

Sunucu kaydırmayı ve sürüklenen pencereyi "şu pikseller şuraya" diye anlatıyor
(`SurfaceToSurface`). Bu 12 bayt aynı işi tarayıcıya yaptırıyor; arkasından
yalnızca açığa çıkan şerit resim olarak geliyor. Kaynak ve hedef üst üste
binebilir. Bölgelerle aynı sıraya girer: kendinden öncekiler çizilmeden
çalışırsa yanlış pikselleri taşır.

Köprü aynı taşımayı kendi kopyasına da uyguluyor, yani tarayıcıda o an ne
olduğunun önemi yok: ikisi aynı kaldığı sürece kalan fark bulunup gönderiliyor.

`test/fallback-test.c` bunu sınıyor: köprünün gerçek kodunu çalıştırıp çıkan
veriden ekranı yeniden kuruyor ve sunucunun çizdiğiyle piksel piksel
karşılaştırıyor.

## `WARN` — ölümcül olmayan uyarı

Payload sabit bir ASCII kod. Arayüz bunu kullanıcının dilinde bir açıklamaya
çeviriyor ve kapatılabilir bir bildirim olarak gösteriyor; oturum çalışmaya
devam eder.

| Kod       | Anlamı                                            |
| --------- | ------------------------------------------------- |
| `no-h264` | Sunucu H.264 göndermiyor, `RECT` yedeğine düşüldü |
