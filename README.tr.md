<div align="center">

<img src="assets/logo/logo-mark.svg" width="96" alt="ShadeTube logosu" />

# ShadeTube

**YouTube Music kataloğu ve kendi kitaplığın — Windows, Linux, macOS ve Android için hızlı, yerel bir uygulamada.**<br/>
Electron yok, telemetri yok. Sıfırdan C++ ile yazılmış, yaklaşık 20 MB'lık tek bir exe.

[![Sürüm](https://img.shields.io/github/v/release/shadesofdeath/ShadeTube?style=flat-square&color=DDFF47&labelColor=0F0D0B&label=s%C3%BCr%C3%BCm)](https://github.com/shadesofdeath/ShadeTube/releases/latest)
[![İndirme](https://img.shields.io/github/downloads/shadesofdeath/ShadeTube/total?style=flat-square&color=DDFF47&labelColor=0F0D0B&label=indirme)](https://github.com/shadesofdeath/ShadeTube/releases)
[![Platform](https://img.shields.io/badge/Windows-10%20%7C%2011-DDFF47?style=flat-square&labelColor=0F0D0B)](#-indir)
[![Linux](https://img.shields.io/badge/Linux-x86__64-DDFF47?style=flat-square&labelColor=0F0D0B)](#linux)
[![macOS](https://img.shields.io/badge/macOS-Apple%20Silicon-DDFF47?style=flat-square&labelColor=0F0D0B)](#macos)
[![Android](https://img.shields.io/badge/Android-arm64-DDFF47?style=flat-square&labelColor=0F0D0B)](#android)
[![Lisans](https://img.shields.io/badge/lisans-BSD--4--Clause-DDFF47?style=flat-square&labelColor=0F0D0B)](LICENSE)
[![Bir kahve ısmarla](https://img.shields.io/badge/Bir%20kahve%20%C4%B1smarla-destek%20ol-DDFF47?style=flat-square&logo=buymeacoffee&logoColor=DDFF47&labelColor=0F0D0B)](https://buymeacoffee.com/berkayay)

[**Web sitesi**](https://shadesofdeath.github.io/ShadeTube/?lang=tr) ·
[**İndir**](https://github.com/shadesofdeath/ShadeTube/releases/latest) ·
[Özellikler](#-özellikler) ·
[Ekran görüntüleri](#-ekran-görüntüleri) ·
[SSS](#-sss) ·
[Kaynaktan derleme](docs/DEVELOPMENT.md) ·
[English](README.md)

<img src="site/img/artist.webp" alt="ShadeTube: sanatçı sayfası" />

</div>

---

ShadeTube bir Windows müzik çalardır. YouTube Music'i ya da açık MusicBrainz kataloğunu hesapsız gezersin;
kitaplığın kendi bilgisayarında durur, Spotify kitaplığını da Spotify'ın veri dışa aktarımından getirirsin. Her şarkı
eşleşen YouTube kaydından çalar. Bir pencereye gömülmüş web sayfası değildir: arayüzün tamamı Direct2D ile çizilir,
anında açılır ve hafif kalır.

## ✨ Özellikler

- 🎵 **Açık katalog** — varsayılan olarak YouTube Music: arama, albümler, tam diskografisiyle sanatçılar, çalma
  listeleri, mood'lar ve ana sayfa akışı; her şarkı tam o kayda sabitlenir. Ya da açık MusicBrainz kataloğu. Hesap
  gerekmez; karşılama ekranında birini seç, istediğin zaman Ayarlar › Katalog'dan değiştir.
- 🎧 **Kitaplığın bilgisayarında** — çalma listeleri, Beğenilen Şarkılar, kayıtlı albümler ve takip ettiğin
  sanatçılar kendi bilgisayarında durur. Kitaplıkta ızgara ya da liste görünümü, sıralama (son çalınanlar, son
  eklenenler, alfabetik, oluşturan) ve hızlı arama.
- 📥 **Spotify kitaplığını içe aktar** — Spotify'ın gizlilik sayfasından verilerini iste (Hesap verileri,
  `my_spotify_data.zip` gelir) ve o zip'i seç: beğenilen şarkılar, çalma listeleri (açıklamaları ve yerel dosyalarıyla),
  kayıtlı albümler ve takip ettiğin sanatçılar katalogda eşleşip kitaplığına eklenir. Katalogda bulunmayan şarkılar
  adıyla tutulur, çalınca YouTube'da bulunur; iki kez içe aktarmak hiçbir şeyi iki kez eklemez. Spotify'a hiçbir şey
  gönderilmez.
- 👥 **Birlikte dinle** — bir oturum başlat, davet bağlantısını paylaş: arkadaşların aynı şarkıyı aynı anda dinler;
  hesap da bizim bir sunucumuz da gerekmez (uçtan uca şifreli). Misafirler şarkı ekler, çalmayı kimin
  yöneteceğine oturum sahibi karar verir. Podcast bölümleri ve radyo istasyonları da paylaşılır; oturum yeniden
  başlatmada sürer.
- 📱 **Telefondan kumanda** — QR kodu tara, aynı Wi-Fi'daki telefonunun tarayıcısından ShadeTube'u yönet: çalma, ses,
  sıra, arama, kitaplığın. Hiçbir şey yüklemen gerekmez; **Bu tarayıcıda çal** ise sekmeyi kendi başına bir oynatıcı
  yapar (web oynatıcı, kısa bir kodla eşleşir).
- 📺 **Cihazda çal** — Chromecast'te, Google / Nest hoparlörde, Android TV'de, DLNA TV ya da alıcıda veya Sonos
  hoparlörde çal; ShadeTube kumanda olarak kalır (kuyruk, ileri sarma, ses, sözler), "Bu bilgisayar" çalmayı aynı
  saniyeden geri getirir.
- 🔎 **Her şeyi ara** — şarkı, albüm, sanatçı ve çalma listesi; "en iyi sonuç" kartı ve yazarken güncellenen
  sonuçlarla.
- 🤝 **Blend** — senin ve bir arkadaşının zevkinden ortak liste ve uyum yüzdesi; sunucu da hesap da gerekmez,
  gönderilmeden önce neyin paylaşıldığını görürsün.
- 📝 **Krediler** — her şarkının icracıları, yazarları, prodüktörleri ve plak şirketi; Şimdi Çalıyor'da ve şarkı menüsünde.
- 🗓️ **Yakında** — dinlediğin ve takip ettiğin sanatçıların duyurulmuş albümleri, MusicBrainz'den; sanatçı sayfasında
  ve Ana sayfada geri sayımla. "Şarkı hakkında" Genius'un şarkı hakkında anlattıklarını ve örneklediği, cover'ladığı ya
  da remiks edildiği şarkıları gösterir.
- 🖱️ **Sürükle bırak** — şarkıları bir listeye, Beğenilen Şarkılar'a ya da sıraya sürükle; Explorer'dan müzik
  dosyası ve klasör bırak, hemen çalsın.
- 🔄 **Liste içe / dışa aktarma** — her listeyi, Beğenilen Şarkılar'ı, bir albümü ya da sırayı M3U8, CSV (Excel),
  XSPF veya JSON olarak kaydet; M3U, XSPF, Exportify / TuneMyMusic / Soundiiz CSV'si ya da bir YouTube / YouTube
  Music listesi bağlantısı kendi listen olarak içe aktarılır.
- 🎧 **Ses YouTube'dan** — otomatik eşleşmeyle gelir; yanlışsa "Yanlış eşleşme?" ile başka
  bir video seçersin (önerilerden, istediğin bir aramadan ya da yapıştırdığın bir YouTube bağlantısından).
- ✨ **Akıllı karıştırma ve Geliştir** — dinlediklerine uyan öneriler: akıllı karıştırma sıraya uyan şarkıları
  karıştırır, Geliştir onları çalma listesinin arasına ekler; beğendiğini tek tıkla listeye kat.
- 📻 **Radyo ve sonsuz çalma** — şarkıdan, sanatçıdan, albümden ya da listeden radyo başlat; sıra bitince benzer
  şarkılarla devam eder.
- 🛠️ **Radyo oluştur ve birden fazla kuyruk** — beşe kadar sanatçı, şarkı, tür ve ruh halinden kendi sonsuz
  istasyonunu kur; "Tanıdık ↔ Keşif" ayarı ve dönem seçimiyle, adını verip kaydet. On adlandırılmış kuyruğa kadar tut;
  her biri kendi yerini, karıştırmasını ve tekrarını hatırlar.
- 📡 **İnternet radyosu** — radio-browser.info'dan türe, ülkeye ya da ada göre binlerce canlı istasyon; favoriler ve o
  an çalan şarkı.
- 🎚️ **Ses** — hazır ayarlı 10 bantlı ekolayzer, akıllı şarkı geçişi (albümler kesintisiz kalır, sessiz bitişler
  atlanır), her şarkıyı aynı seviyede çalan ses dengeleme, tonu bozmadan çalma hızı ve çıkış aygıtı seçimi.
  YouTube'un en iyi sesini (Opus) ShadeTube kendisi çözer; isteğe bağlı WASAPI özel modu her şarkıyı kendi örnekleme
  hızında çalar. YouTube Premium hesabı ve YouTube Music girişiyle **Maksimum** kalite Premium'un 256 kbps sesini
  çalar. Oynatıcı çubuğundaki bir rozet çalanın kodek ve bit hızını gösterir.
- 🔀 **AutoMix** — şarkılar bir DJ miksi gibi birbirine akar: vuruşlar, ölçüler ve cümleler bulunur, sonraki
  şarkının temposu perdesi değişmeden eşlenir, bas hatları güçlü vuruşta yer değiştirir.
- 🎧 **Kulaklık düzeltmesi** — kulaklığını AutoEq veritabanından (binlerce model) seç ya da ParametricEQ / Equalizer
  APO dosyası içe aktar; her çıkış cihazı kendi profilini tutar. Crossfeed, kulaklıktaki stereoyu hoparlöre
  benzetir.
- ⛔ **Kara liste** — engellediğin şarkı ve sanatçılar kendiliğinden hiç çalmaz.
- 🧹 **İçerik filtreleri ve türler** — yapay zekâ müziğini işaretle ya da gizle (yaklaşık 11 000 yapay zekâ
  sanatçısından oluşan topluluk listesi), müstehcen şarkıları atla, bir şarkıyı 30 gün ertele, her listeyi türe göre
  süz (`tür:rock`).
- 🙈 **Gizli oturum ve kulaklık** — gizli oturum hiçbir şey kaydetmez (geçmiş, istatistik, scrobble, Discord);
  kulaklık ya da Bluetooth kulaklık ayrılınca müzik durur, aramalarda ses kısılabilir ya da duraklatılabilir.
- ⬇️ **Çevrimdışı indirme** — şarkıları ShadeTube'un içinde çevrimdışı çalmak için indir: akışın orijinal sesi,
  yeniden kodlanmadan, uygulamanın kendi veri klasöründe saklanır; SponsorBlock bölümleri indirilen şarkı çalarken
  (çevrimdışıyken de) atlanır. Dinlediğin şarkılar boyutu sınırlı bir
  önbellekte tutulur ve anında (çevrimdışıyken de) başlar; Beğenilen Şarkılar,
  çalma listeleri ve albümler kendiliğinden indirilip güncel tutulabilir; senkrondan çıkardığın şarkılar geri gelmez.
- 📁 **Yerel dosyalar** — kendi klasörlerin: MP3, FLAC, M4A/ALAC, AAC, WAV ve WMA, etiket ve kapaklarıyla; klasör
  klasör gez, etiketlerini ve kapaklarını düzenle (MP3, FLAC, M4A), tek şarkıda ya da topluca.
- 🎙️ **Podcastler** — Apple Podcasts dizininde ara ya da herhangi bir RSS beslemesini ekle; abone ol, yeni bölümleri
  gör, kaldığın yerden devam et, bölüm notlarını oku ve bölümleri çevrimdışı dinlemek için indir.
- 📚 **Sesli kitaplar** — LibriVox gönüllülerinin okuduğu, telifi kalkmış ücretsiz sesli kitaplar: ara, dile ve türe
  göre gez, bölümleri okuyanlarıyla gör, kaldığın yerden devam et ve çevrimdışı dinlemek için indir.
- 📑 **Bölümler ve dökümler** — podcast bölümleri ilerleme çubuğunda ve kendi sekmesinde, konuşmacı adlarıyla senkron
  dökümler; sohbet programları için "Sessizliği kısalt" ve "Ses netleştirme", istersen programa özel.
- 🎬 **Video modu** — şarkının klibini Şimdi Çalıyor'da ya da her zaman üstte duran kendi penceresinde izle; görüntü
  ShadeTube'un kendi sesine uyar (ekolayzer, geçiş ve hız çalışmaya devam eder). Yalnızca ses olarak yüklenmiş
  şarkılarda resmi klip bulunur ve sese hizalanır.
- 👆 **Şarkı önizleme** — bir şarkıya, albüme, listeye ya da sanatçıya basılı tut, 20 saniyesini dinle; bırakınca
  çalan şarkı kaldığı yerden devam eder.
- 🎤 **Senkron şarkı sözleri** — LRCLIB'den ya da kendi `.lrc` dosyalarından; bir
  satıra tıkla, oraya atla, zamanlama kaymışsa düzelt ya da sözleri söylendikçe dolduran tam ekran karaoke
  görünümünü aç. İndirilenlerin yanına `.lrc` kaydedilir. Birkaç satırı
  kapaklı bir görsel kart olarak paylaş. Sözler yanlışsa başka bir sonuç seç, dosyadan yükle ya da o şarkı için kapat.
- 🔤 **Kelime kelime şarkı sözleri** — sözler kelime kelime (kaynakta varsa hece hece) dolar; Apple Music, KuGou,
  NetEase ve LRCLIB'den, düetler ve arka vokallerle; kaynakları istediğin sıraya koy.
- 📊 **İstatistikler** — gerçek dinleme süren; son 7 gün, 30 gün ya da tüm zamanların en çok dinlenenleri,
  yıl özeti, dinleme saatlerin (ısı haritası) ve Spotify'ın veri indirmesinden, Last.fm'den
  ya da ListenBrainz'den içe aktarılan geçmişin. Sanatçı dünya haritası dinlediğin müziğin nereden geldiğini
  gösterir; her ülkenin listelerinden yeni müzik keşfedebilirsin.
- ✨ **Senin için listeler** — günün o saatine göre bir günün listesi, birlikte dinlediğin sanatçılardan günün karışımları (araya yeni şarkılar katılır), bu
  ayın favorileri, yeni keşiflerin, unutulan beğeniler, tüm zamanların ve her yılın en iyileri: kendi dinlediklerinden
  bilgisayarında oluşan, her gün yenilenen listeler.
- ⏭️ **SponsorBlock** — çalarken konuşma, sponsor ve tanıtım bölümlerini atlar.
- 🪟 **Windows'a tam uyum** — medya tuşları ve kilit ekranı kontrolleri, görev çubuğu düğmeleri ve ilerlemesi,
  üç boyutlu mini oynatıcı (şerit, kare kapak, sözlü geniş), sistem tepsisi, koyu / açık / sistem teması, Windows ile başlatma (istersen tepside).
- 🎨 **Sana göre görünüm** — tema stüdyosu (AMOLED, Kuzey, Sepya, Grafit, Pastel, Kar ya da kendi teman; renk
  seçici, köşe yuvarlaklığı ve yüklü her yazı tipi; temalar dışa / içe aktarılır); vurgu rengi kapağa uyar (başlık çubuğu, görev çubuğu ve tepsi ikonları da); genişliği
  ayarlanan ya da ikon şeridine daralan kenar çubuğu (Ctrl+B), %80–150 arayüz ölçeği (Ctrl + / −), sıkı şarkı
  listeleri, her yerde akıcı kaydırma, müzik çalarken vurgu renginde bir kenar ışığı ve isteğe bağlı Windows 11 Mica
  arka planı.
- 🏠 **Ana sayfayı düzenle** — Ana sayfanın raflarını sırala ve gizle; albüm, liste ya da sanatçıları en üste sabitle.
- ⌨️ **Klavyeyle her şey** — her şeye ulaşan komut paleti (Ctrl+K), tam klavye desteği, değiştirilebilir kısayollar
  ve uygulama arka plandayken de çalışan isteğe bağlı genel kısayollar.
- 🔗 **Scrobble ve durum** — Last.fm, ListenBrainz, YouTube Music geçmişin ve Discord'da "dinliyor"; beğenilerin ve
  çalma listelerin YouTube Music'e de senkronize edilebilir (hepsi isteğe bağlı).
- 📋 **Bağlantı yapıştır** — Ara'ya (ya da her yerde Ctrl+V ile) yapıştırdığın YouTube, YouTube Music veya MusicBrainz
  bağlantısı albümü, listeyi ya da sanatçıyı açar; şarkıyı veya videoyu çalar.
- 🛟 **Yedek ses kaynağı** — YouTube çalışmazsa Piped / Invidious sunucuları, sonra SoundCloud (varsayılan olarak kapalı).
- 🌐 **Proxy** — ShadeTube'un tüm trafiğini bir HTTP ya da SOCKS5 proxy üzerinden gönder (kullanıcı adı ve
  parolayla) ya da sistem proxy'sini yok say; değişiklikler hemen uygulanır, "Bağlantıyı test et" çalışıp çalışmadığını söyler.
- 🌍 **12 dil** — Türkçe, English, Deutsch, Español, Français, Português (BR), Русский, Українська,
  Bahasa Indonesia, 日本語, 한국어, 简体中文.
- 🎧 **Şarkıyı tanı** — ShadeTube bilgisayarında (bir video, bir oyun) ya da odada çalan şarkıyı birkaç saniye dinler
  ve hangi şarkı olduğunu söyler; bilgisayarından yalnızca bir parmak izi çıkar.
- ✍️ **Söz araçları** — düz sözleri şarkıya eşlik ederek kendin zamanla (istersen LRCLIB'e gönder), Japonca, Korece ve
  Kiril sözleri Latin harfleriyle oku, hatırladığın bir dizeden şarkıyı bul.
- 🧩 **Kurallı listeler** — "beğenilmiş, 10'dan az dinlenmiş, 150–175 BPM": kurallarından kendiliğinden dolan ve güncel
  kalan listeler.
- 🥁 **BPM** — şarkılarının temposu sütun olarak; sıralama ve filtre için. Etiketten okunur ya da bilgisayarında ölçülür.
- 🎼 **Ton ve Akıllı sırala** — şarkılarının tonu (Camelot "8A" ya da "A min") sütun ve kural alanı olarak;
  "Akıllı sırala" bir listeyi ya da kuyruğu ton, tempo ve enerji akacak şekilde dizer, önizleme ve geri almayla.
- 🌈 **Görselleştirici** — kapağın renklerinde tam ekran görünüm: spektrum, halka, dalga ya da aurora (V tuşu).
- ⚡ **Hafif ve kendini güncelleyen** — yaklaşık 20 MB'lık bir exe; kurmadan çalışan taşınabilir zip'i ya da kullanıcına
  kuran kurulumu seç (yönetici izni gerekmez). Yeni sürümler uygulama içinden güncellenir.
- 🔒 **Gizlilik** — telemetri yok, bizim bir sunucumuz yok. Kitaplığın ve dinleme geçmişin bilgisayarında kalır.

## 📸 Ekran görüntüleri

| | |
|---|---|
| ![Arama](site/img/search.webp) | ![Şimdi Çalıyor](site/img/lyrics.webp) |
| **Arama** — şarkı, albüm, sanatçı, çalma listesi; yazarken | **Şimdi Çalıyor** — kapağın renklerinde senkron sözler |
| ![Kitaplık](site/img/libgrid.webp) | ![İstatistikler](site/img/stats2.webp) |
| **Kitaplık** — çalma listeleri, albümler, sanatçılar ve senin için listeler | **İstatistikler** — dinleme süren ve en çok dinlediklerin (örnek veri) |
| ![Görselleştirici](site/img/visualizer.webp) | ![Kurallı liste](site/img/bpm.webp) |
| **Görselleştirici** — spektrum, halka, dalga ya da aurora | **Kurallı listeler** — kendiliğinden dolan listeler |
| ![Şarkıyı tanı](site/img/recognize.webp) | ![Söz senkronlayıcı](site/img/sync.webp) |
| **Şarkıyı tanı** — bilgisayarda ya da odada çalan şarkı | **Söz senkronlayıcı** — sözleri şarkıya eşlik ederek zamanla |
| ![Açık tema](site/img/light.webp) | ![Kurulum](site/img/setup.webp) |
| **Açık tema** — altı hazır tema ya da kendi teman | **Kurulum** — uygulamanın kendi tasarımında |

Daha fazlası, tam boyutta: [sitedeki galeri](https://shadesofdeath.github.io/ShadeTube/?lang=tr#gallery).

## ⬇ İndir

1. [Son sürümden](https://github.com/shadesofdeath/ShadeTube/releases/latest) **`ShadeTube-<sürüm>-setup.exe`**
   (kullanıcına kurar: Başlat menüsü, isteğe bağlı masaüstü kısayolu, Windows'un yüklü uygulamalarında görünür; yönetici
   izni gerekmez) ya da **`ShadeTube-<sürüm>-win64.zip`** (taşınabilir: bir klasöre çıkar) dosyasını indir.
2. Kurulumu ya da zip'teki **`ShadeTube.exe`**'yi çalıştır. Exe henüz imzalı olmadığı için Windows SmartScreen "bilinmeyen yayımcı"
   uyarısı verebilir: **Ek bilgi → Yine de çalıştır**.
3. **YouTube Music ile keşfet** ya da **MusicBrainz ile keşfet**'i seç; hesap gerekmez. Spotify'dan mı geliyorsun?
   **Spotify kitaplığını içe aktar…** onu Spotify'ın veri dışa aktarımından getirir (bkz. [SSS](#-sss)).

**Ya da bir paket yöneticisiyle:**

```powershell
scoop bucket add shadetube https://github.com/shadesofdeath/ShadeTube
scoop install shadetube/shadetube
winget install shadesofdeath.ShadeTube   # paket winget'e kabul edildikten sonra
```

Güncellemeler iki sürümde de günde bir kez denetlenir ve tek tıkla kurulur. Kurulum sessiz de çalışır
(`ShadeTube-<sürüm>-setup.exe /S`).

**Gereksinimler:** Windows 10 (1809 ve sonrası) ya da Windows 11, 64 bit. İsteğe bağlı YouTube Music girişi
(dinleme geçmişin için) Microsoft Edge WebView2 Runtime ister; Windows 11'de hazır gelir
([Windows 10 için indir](https://developer.microsoft.com/microsoft-edge/webview2/)).

### Linux

ShadeTube Linux'ta (x86_64) da çalışır: aynı uygulama, aynı çizimle, GTK 4 üzerinde.
[Son sürümden](https://github.com/shadesofdeath/ShadeTube/releases/latest) sistemine uyan dosyayı indir (her birinin `.sha256`'sı
yanındadır):

| Dosya | Nerede | Kurulum |
|---|---|---|
| `shadetube_<sürüm>-1.ubuntu24.04_amd64.deb` | Ubuntu 24.04 ve ona dayanan dağıtımlar (Linux Mint 22, Pop!_OS 24.04...) | `sudo apt install ./shadetube_*_amd64.deb` |
| `shadetube_<sürüm>-1.ubuntu26.04_amd64.deb` | Ubuntu 26.04 ve ona dayanan dağıtımlar (MelloraOS) | aynı |
| `ShadeTube-<sürüm>-x86_64.flatpak` | Flatpak olan her dağıtım (Fedora, Arch, openSUSE, Debian...) | `flatpak install --user ./ShadeTube-*-x86_64.flatpak` |
| `ShadeTube-<sürüm>-x86_64.AppImage` | GTK 4.14 ve sonrası ile WebKitGTK 6.0 olan dağıtımlar | `chmod +x ShadeTube-*.AppImage`, sonra çalıştır |

`.deb`'in ihtiyaç duyduklarını apt kurar. Flatpak ilk seferde GNOME çalışma ortamını Flathub'dan kurar (yaklaşık
450 MB). AppImage kendi FFmpeg'ini taşır; GTK 4, WebKitGTK 6.0 (YouTube Music girişi), libcurl ve libsecret'i sistemden
kullanır, bunların kurulu olması gerekir: Ubuntu'da `sudo apt install libgtk-4-1 libwebkitgtk-6.0-4 libsecret-1-0`,
Arch'ta `sudo pacman -S gtk4 webkitgtk-6.0 libsecret`, Fedora'da `sudo dnf install gtk4 webkitgtk6.0 libsecret`. Güncellemek için yeni paketi
aynı şekilde kur: uygulama içi güncelleyici yalnızca Windows'ta.

Linux'ta henüz olmayanlar: güncellemeleri uygulamanın içinden kurmak (yeni sürüm çıkınca ShadeTube haber verir), özel
kipte ses (Windows'ta WASAPI özel kip), görev çubuğu düğmeleri ve atlama listeleri, genel kısayol tuşları (medya
tuşları masaüstü üzerinden çalışır), mini oynatıcıyı ya da video penceresini üstte tutmak, Japonca şarkı sözü
romanizasyonunda kanji okunuşları (kana romanize edilir).

### macOS

ShadeTube, Apple Silicon'lı Mac'lerde macOS 26 ve sonrasında çalışıyor: Linux'la aynı GTK 4 koduyla aynı uygulama.
[Son sürümden](https://github.com/shadesofdeath/ShadeTube/releases/latest) **`ShadeTube-<sürüm>-arm64.dmg`**
dosyasını (`.sha256`'sıyla) indir, aç ve **ShadeTube**'u **Uygulamalar** klasörüne sürükle.

Uygulamanın henüz Apple Developer ID imzası yok, bu yüzden macOS onu ilk açışta engeller. Bir kereliğine:

1. ShadeTube'u aç. macOS, Apple kötü amaçlı yazılım denetimi yapamadığı için açılmadığını söyler: **Bitti**'ye tıkla.
2. **Sistem Ayarları → Gizlilik ve Güvenlik**'i aç ve **Güvenlik** bölümüne in. ShadeTube'un engellendiğini söyleyen
   satırın yanında **Yine de Aç**'a tıkla.
3. Bir kez daha **Yine de Aç**'a tıkla ve parolan ya da Touch ID ile onayla.

Bundan sonra her uygulama gibi açılır. Şarkı tanıma ilk seferde mikrofon ya da Sistem Sesi Kaydı izni ister,
bildirimler de izin ister.

macOS pencere düğmeleri, menü çubuğu (⌘Q, ⌘,), menü çubuğu simgesi, Denetim Merkezi'nde Şimdi Çalıyor, medya tuşları,
bildirimler, ⌘ kısayolları, oturum açılınca başlatma, şarkı tanıma (mikrofon ve sistem sesi) ve kulaklık çıkınca
duraklatma var. Kitaplığın ve oturumun `~/.local/share/ShadeTube`, ayarlar `~/.config/ShadeTube`, önbellek
`~/.cache/ShadeTube` içindedir (Linux'taki gibi); kaldırmak için ShadeTube'u Uygulamalar'dan Çöp Sepeti'ne taşı ve bu
klasörleri sil. macOS'ta henüz olmayanlar: Developer ID imzası, Intel Mac'ler ve güncellemeleri uygulamanın içinden
kurmak (ShadeTube yeni sürüm çıkınca haber verir). macOS desteği [@bastiman85](https://github.com/bastiman85)'in
katkısıdır.

Kendin derlemek için gereken Homebrew paketleri ve derleme adımları [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#macos)'de,
neyin nasıl çalıştığı [3.88](docs/DEVELOPMENT.md#388-macos-port)'de.

### Android

ShadeTube, 64 bit ARM (arm64) telefonlarda Android 10 ve sonrasında çalışır: telefona uyan düzeniyle (alt gezinme,
dokunma hareketleri) aynı uygulama. Telefonundan [son sürümü](https://github.com/shadesofdeath/ShadeTube/releases/latest)
aç, **`ShadeTube-<sürüm>-android.apk`** dosyasını (`.sha256`'sıyla) indir ve aç. İlk seferde Android, tarayıcının ya
da dosya yöneticinin uygulama yükleyip yükleyemeyeceğini sorar: izin ver, sonra **Yükle**'ye dokun.

ShadeTube yeni sürüm çıkınca haber verir ve uygulamanın içinden kurar; Android onay ister (ilk seferde ShadeTube'un
uygulama yüklemesine izin vermeni de). Android'de olmayanlar: mini oynatıcı ve öbür pencereler, yayınlama (cast),
telefondan kumanda (uygulama zaten telefonda), çıkış aygıtı seçimi, masaüstü bildirimleri (medya bildirimi çalışır),
Discord durumu, dosya pencereleri ve sistem sesinden şarkı tanıma (mikrofon çalışır).

## ❓ SSS

**Spotify hesabı gerekir mi?** Hayır. Katalog YouTube Music ya da MusicBrainz'dir, ses YouTube'dan çalar. Spotify
kitaplığını getirmek için [Spotify'ın gizlilik sayfasından](https://www.spotify.com/account/privacy/) verilerini iste
(**Hesap verileri**; Spotify `my_spotify_data.zip` dosyasını e-postayla gönderir, birkaç gün sürebilir), sonra
karşılama ekranında ya da **Ayarlar → Katalog**'da **Spotify kitaplığını içe aktar…**'ı seçip zip'i (ya da açılmış
klasörünü veya `.json` dosyalarını) göster. Beğenilen şarkılar, çalma listeleri, kayıtlı albümler ve takip ettiğin
sanatçılar kitaplığına eklenir; Spotify'a hiçbir şey gönderilmez. Spotify dinleme geçmişin (Extended streaming
history) **İstatistikler**'den içe aktarılır.

**Şifrem güvende mi?** ShadeTube şifreni hiç görmez. Tek giriş, isteğe bağlı YouTube Music girişi (dinleme geçmişin,
beğenilerin ve çalma listelerin için), Google'ın kendi sayfasında yapılır; ShadeTube yalnızca oturum çerezlerini,
Windows DPAPI ile şifreleyip `%LOCALAPPDATA%\ShadeTube` içinde saklar.

**Bir şarkı yanlış sürümden çalıyor.** Sağ tıkla → **YouTube kaynağını değiştir** ya da Şimdi Çalıyor ekranında
**Yanlış eşleşme?**. Seçimin hatırlanır.

**Dosyalarım nerede?** Ayarlar, kitaplık ve önbellek: `%LOCALAPPDATA%\ShadeTube`. ShadeTube'un içinde çevrimdışı
çalmak için indirilenler: `%LOCALAPPDATA%\ShadeTube\downloads` (0.18'den önce indirilenler kaydedildikleri yerde
kalır). Çökme raporları (hiçbir yere gönderilmez): `%LOCALAPPDATA%\ShadeTube\crashes`.

**Nasıl kaldırırım?** Kurduysan: Windows Ayarlar → Uygulamalar → Yüklü uygulamalar → ShadeTube → Kaldır.
Taşınabilir kullanımda: `ShadeTube.exe`'yi ve `%LOCALAPPDATA%\ShadeTube` klasörünü sil.

**Linux sürümü var mı?** Evet (x86_64): sürümler sayfasında Ubuntu 24.04 / 26.04 ve onlara dayanan dağıtımlar için
`.deb`, bir Flatpak ve bir AppImage bulunur; henüz olmayanlar için [Linux](#linux) bölümüne bak. Linux'ta kitaplığın ve oturumun `~/.local/share/ShadeTube`, ayarlar
`~/.config/ShadeTube`, önbellek `~/.cache/ShadeTube` içindedir (Flatpak bunları
`~/.var/app/io.github.shadesofdeath.ShadeTube/` altında tutar), indirilenler `~/.local/share/ShadeTube/downloads`
içinde. Kaldırmak için `sudo apt remove shadetube` ya da `flatpak uninstall io.github.shadesofdeath.ShadeTube`.
macOS (Apple Silicon) için bkz. [macOS](#macos).

**ShadeTube'u yapay zekâ mı yazıyor?** Evet. Kodun çoğunu Anthropic'in yapay zekâ modeli Claude yazıyor; commit'lerde
de ortak yazar olarak görünüyor. ShadeTube'un ne olacağına ben karar veriyorum ve her değişikliği yayından önce test
ediyorum; kaynak kodun tamamı herkesin okuyup değerlendirmesi için burada. Bir müzik çaları iyi yapan hızlı, kararlı ve
gizliliğe saygılı olmasıdır — eksik bulduğun bir kod olursa issue ya da pull request açman yeterli.

## 🔒 Gizlilik

ShadeTube'un sunucusu yoktur ve hiçbir veri toplamaz. Doğrudan şunlarla konuşur: YouTube (ses), LRCLIB (sözler),
SponsorBlock (bölümler; video açık edilmeden, hash önekiyle sorulur), MusicBrainz / Cover Art Archive / ListenBrainz
(açık katalog, krediler ve yakında çıkacaklar) ve GitHub (güncelleme denetimi). Podcastler,
Apple'ın podcast dizinini (arama ve listeler) ve her programın kendi besleme ve ses sunucusunu yalnızca sen açınca
kullanır; internet radyosu radio-browser.info'yu ve istasyonların kendisini, sesli kitaplar LibriVox'u ve Internet
Archive'ı kullanır. YouTube Music (katalog olarak, dünya haritasındaki ülke listeleri için, bir de giriş yapıp açarsan
dinleme geçmişin, beğenilerin ve çalma listelerin için) ve Wikipedia (MusicBrainz kataloğunda sanatçı biyografileri)
yalnızca o modlarda kullanılır. Spotify kitaplığını içe aktarmak diskindeki bir dosyayı okur; şarkılarını eşlemek
için yalnızca kataloğa sorulur. Birlikte dinleme ve Blend uçtan uca
şifreli olarak açık MQTT sunucularını kullanır. Last.fm, ListenBrainz scrobble,
Discord ve Piped / Invidious / SoundCloud yalnızca sen açarsan kullanılır.

## 🛠 Kaynaktan derleme

*Desktop development with C++* bileşeniyle Visual Studio 2022 veya daha yenisi, ardından:

```bat
build.bat Release
```

Tek exe `build\Release\bin\ShadeTube.exe` olarak çıkar. Linux'ta [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#1-build-and-run)'deki
derleme bağımlılıklarını kur, sonra `cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/release`;
`.deb`, AppImage ve Flatpak'i `tools/package-linux.sh` yapar. macOS'ta orada listelenen Homebrew paketlerini kur,
sonra `./build-mac.sh Release && packaging/macos/make-app.sh build/mac-release` komutu
`build/mac-release/ShadeTube.app`'i yapar. Mimari, kurallar, testler ve sürüm yayınlama
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)'de; sürüm notları [CHANGELOG.md](CHANGELOG.md)'de. Çeviriler
[`assets/i18n`](assets/i18n) klasöründe (anahtar Türkçe metindir) — düzeltmelere açığız.
Katkı vermek ister misin? Hata bildirimi ve PR'lar için [CONTRIBUTING.md](CONTRIBUTING.md)'ye bak.

## ⚖️ Yasal uyarı

ShadeTube bağımsız bir projedir; Spotify, YouTube, Google ya da bağlandığı diğer servislerle bir bağlantısı
yoktur ve onlar tarafından desteklenmez. Tüm markalar sahiplerine aittir. YouTube'un ve YouTube Music'in web uç
noktalarını resmî olmayan yoldan kullanır — kullanım sorumluluğu sana aittir; kullandığın servislerin koşullarına ve
sanatçıların haklarına saygı göster.

## ☕ ShadeTube'u destekle

ShadeTube ücretsiz, reklamsız ve hiçbir veri toplamıyor; tek bir kişi boş zamanında geliştiriyor. Her gün
kullandığın oynatıcı olduysa bana bir kahve ısmarlayabilirsin — güncellemelerin sürmesine yardım eder. Teşekkürler!

<a href="https://buymeacoffee.com/berkayay"><img src="https://img.shields.io/badge/Bir%20kahve%20%C4%B1smarla-buymeacoffee.com%2Fberkayay-DDFF47?style=for-the-badge&logo=buymeacoffee&logoColor=0F0D0B&labelColor=DDFF47&color=0F0D0B" alt="Bir kahve ısmarla" /></a>

Aynı bağlantı uygulamada da var: Ana sayfada (kapatılabilen küçük bir kart), Ayarlar › Hakkında'da ve tepsi menüsünde.

## 🙏 Teşekkürler

Fikir için [Spotube](https://github.com/KRTirtho/spotube) ·
C++ akış kütüphanesinin tasarımını izlediği [YoutubeExplode](https://github.com/Tyrrrz/YoutubeExplode) ·
[LRCLIB](https://lrclib.net) · [SponsorBlock](https://sponsor.ajay.app) ·
[MusicBrainz](https://musicbrainz.org) ve [ListenBrainz](https://listenbrainz.org) ·
[LibriVox](https://librivox.org) ve [Internet Archive](https://archive.org) · [Natural Earth](https://www.naturalearthdata.com) ·
[nlohmann/json](https://github.com/nlohmann/json) ·
[Bricolage Grotesque](https://github.com/ateliertriay/bricolage) ve [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) yazı tipleri.
Ayrıntılar: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Koda katkı veren herkese teşekkürler: [@andrsrjld](https://github.com/andrsrjld) (Linux giriş düzeltmesi),
[@BlackSoul1337](https://github.com/BlackSoul1337) (karıştırma düğmesi düzeltmesi, Spotify'ın kendi akıllı karıştırma
önerileri), [@bastiman85](https://github.com/bastiman85) (macOS sürümü ve indirmesi, IPv4 / IPv6 yeniden denemeleri, web
oynatıcı), [@deDannyHH](https://github.com/deDannyHH) (Maksimum ses kalitesi, kalite rozeti, düz ilerleme çubuğu,
arka planda grafiklerin bırakılması ve YouTube Music geçmişini gerçek bir hesapla denemesi),
[@aziz-mokni](https://github.com/aziz-mokni) (Android sürümü) ve [@lucasdmarshall](https://github.com/lucasdmarshall)
(öğrenen öneriler). Hataları ve fikirleri
[issue'larda](https://github.com/shadesofdeath/ShadeTube/issues) bildiren herkese de teşekkürler. Tüm katkıda
bulunanlar: [contributors](https://github.com/shadesofdeath/ShadeTube/graphs/contributors).

## 📄 Lisans

[BSD 4-Clause](LICENSE) © shadesofdeath
