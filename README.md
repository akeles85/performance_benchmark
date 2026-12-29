# ipcbench

Zamanlayıcıyla uyanma ve mesaj gecikmesini doğrudan platform üzerinde ölçer: tek
bir process'in thread'leri arasında (`intra`) ve iki process arasında (`inter`).
İkisini de destekleyen yöntemler her iki durumda aynı kodu kullanır; aradaki fark
process sınırının maliyetidir.

    planlanan uyanma gerçek uyanma  mesaj ulaştı          cevap geldi
         |---- wake ----|---- oneway ----|                     |
                        |---------------- rtt -----------------|
         |------------------------ cycle ----------------------|

Şema tek bir mesajlaşma döngüsünü gösterir; zaman soldan sağa akar. Gönderen
taraf (requester) mesajı yollar, karşı taraf (responder) cevaplar:

1. **planlanan uyanma**: gönderenin uyanması gereken an.
2. **gerçek uyanma**: gerçekten uyandığı an, genelde biraz geç. Uyanır uyanmaz
   mesajı gönderir.
3. **mesaj ulaştı**: mesaj karşı tarafa vardı.
4. **cevap geldi**: cevap gönderene geri döndü.

| Ölçüm | Aralık | Ne anlatır |
|---|---|---|
| `wake` | 1 → 2 | zamanlayıcının göndereni ne kadar geç uyandırdığı |
| `oneway` | 2 → 3 | mesajın karşıya ulaşma süresi |
| `rtt` | 2 → 4 | gidiş-dönüş süresi |
| `cycle` | 1 → 4 | planlanan andan itibaren tüm döngü: `wake` + `rtt` |

Temsili sayılarla bir örnek: gönderen 170 µs geç uyanır (`wake`), mesaj 10 µs
sonra karşıya ulaşır (`oneway`), cevap ise uyanmadan 22 µs sonra gelir (`rtt`).
Bu durumda `cycle` 170 + 22 = 192 µs olur ve 1000 µs'lik periyoda rahatça sığar.

*Miss* (kaçırılan deadline), periyodu içinde bitmeyen döngüdür. Döngünün geç
bitmesi ya da önceki döngü uzadığı için hiç başlayamaması fark etmez (hiç
başlayamayanlar CSV'de `skipped_cycles`).

- **İletişim yöntemlerini karşılaştırmak için** `rtt` ve `oneway` değerlerine
  bakın.
- **Gerçek zamanlı davranışı değerlendirmek için** `wake` ve `cycle` değerlerine
  bakın; tipik değere (p50) değil, p99.9 ve max'a.

`--periods 0` ile döngüler ara vermeden arka arkaya çalışır. Planlanan bir uyanma
anı olmadığı için `wake`, `cycle` ve miss ölçülmez.

## cyclictest ile farkı

Linux'taki `cyclictest` tek bir şeyi ölçer: bir thread'in zamanlayıcıyla ne kadar
geç uyandığını. Yüksek öncelikli bir thread belirli bir ana kadar uyur, uyanınca
saati okur ve aradaki farkı kaydeder. Bu değer yukarıdaki `wake`'in karşılığıdır;
mesajlaşma ve ikinci bir process yoktur.

| | `cyclictest` | `ipcbench` |
|---|---|---|
| Soru | İşletim sistemi thread'i ne kadar geç uyandırıyor? | İletişim dahil tüm döngü zamanında bitiyor mu? |
| Ölçümler | uyanma gecikmesi | `wake`, `oneway`, `rtt`, `cycle`, miss |
| Uyandıran | zamanlayıcı | zamanlayıcı, ardından mesaj (`spin` uyumaz, yoklar) |
| Intra / inter karşılaştırması | yok | var, asıl amaç bu |
| CPU | tüm CPU'ları aynı anda ölçebilir (`-S`) | zamanlayıcı tek CPU'da, mesajlar bir veya iki CPU'da |
| Gecikmenin nedenini bulma | eşik aşılınca kernel izlemesini durdurabilir (`-b`) | yok |

Bir sistem `cyclictest`'te iyi görünüp yine de deadline kaçırabilir: döngüde
uyanmaya ek olarak iki mesaj geçişi vardır ve her biri gecikebilir. Bu yüzden
ikisini birlikte kullanın:

1. **Önce `cyclictest`**: kernel ve donanım uygun mu? Max değeri kötüyse
   iletişimi ölçmeden önce sistemi ayarlayın.
2. **Sonra `ipcbench`**: iletişim ne kadar ekliyor, hangi yöntem daha uygun?

### Sonuçları cyclictest ile doğrulama

Linux'ta `rt-tests` paketini kurup şu betiği çalıştırın. İki aracı aynı periyot,
öncelik ve CPU ile sırayla çalıştırır, sonuçları yan yana yazar:

    sudo sh scripts/compare_cyclictest.sh -i 1000 -D 60 -r 3

Burada `-i` periyot (µs), `-D` her çalıştırmanın süresi (saniye), `-r` tur
sayısıdır. p50 ve p99 farkı, tek bir aracın kendi turları arasındaki farktan büyük
değilse sonuçlar uyuşuyor demektir. Max nadir olaylara bağlıdır; onu yalnızca uzun
çalıştırmalarda karşılaştırın.

Emüle edilen bir Linux makinesinde (QEMU, `cyclictest` 2.10, 10 ms periyot, 3 × 5
saniye) alınan sonuç, µs:

| | ortalama p50 | ortalama p99 |
|---|---|---|
| `cyclictest` | 1066,7 | 2231,0 |
| `ipcbench` | 1092,3 | 2217,3 |

Bu, iki aracın aynı şeyi ölçtüğünü gösterir; değerlerin yüksekliği emülasyondan
gelir. Gerçek donanımda karşılaştırma henüz yapılmadı.

Uyanma bir periyottan fazla gecikirse iki araç uyuşmaz: `cyclictest` geçmiş
anları atlar, `ipcbench` ise bir tam periyot geçmedikçe döngüyü geç de olsa
çalıştırır. Betik bu durumda uyarır; daha uzun bir periyot seçin. Betik yalnızca
`wake`'i doğrular, `oneway` ve `rtt`'nin `cyclictest`'te karşılığı yoktur.

## Zamanlayıcı yöntemleri

`timer` testinde mesajlaşma yoktur; thread yalnızca uyanır ve saati okur. Bu
testi tek başına çalıştırmak için:

    sudo ./build/ipcbench --scopes timer --periods 1000,5000 --duration 60

`--timers` ile yöntem seçilir; varsayılan olarak hepsi denenir. `via` sütunu
hangisinin kullanıldığını gösterir.

| Yöntem | Platform | Nasıl bekler |
|---|---|---|
| `nanosleep` | Linux, Xenomai, VxWorks | mutlak zamana kadar `clock_nanosleep`; varsayılan, `cyclictest` de bunu kullanır |
| `timerfd` | Linux | `timerfd` üzerinde `read`; zamanlayıcıyı `epoll` ile başka olaylarla birlikte beklemek gerektiğinde |
| `posix` | Linux | `timer_create` ve `sigwaitinfo` ile sinyal bekler |
| `deadline` | Linux | `nanosleep` gibi bekler, ama thread `SCHED_FIFO` yerine `SCHED_DEADLINE` ile çalışır |
| `hires` | Windows | yüksek çözünürlüklü waitable timer; varsayılan |
| `waitable` | Windows | normal waitable timer, 1 ms sistem tick'i ile |
| `sleep` | Windows | `Sleep()`, 1 ms sistem tick'i ile |
| `hybrid` | tümü | varsayılan yöntemle biraz erken uyanır (Linux 100 µs, Windows 600 µs), kalan süreyi yoklayarak bekler |
| `spin` | tümü | hiç uyumaz, saati sürekli okur; alt sınırı verir, bir CPU'yu tamamen meşgul eder |

`intra` ve `inter` testleri her zaman varsayılan yöntemle uyanır. Kısa
periyotlarda `hybrid` de CPU'nun önemli bir kısmını yoklamaya harcar ve o CPU'da
düşük öncelikli işlere daha az yer bırakır.

`deadline` ile `nanosleep` arasındaki fark yalnızca scheduler'dan gelir.
`SCHED_DEADLINE` thread'leri tüm `SCHED_FIFO` thread'lerinden önce çalışır; kernel
her periyotta ayrılan süreyi (burada periyodun yarısı) aşan thread'i durdurur.
Kernel bu sınıfta tek CPU'ya sabitlemeye genelde izin vermediği için thread CPU
değiştirebilir; `cpus` sütununda `any` yazar, CSV'de `requester_cpu` boş kalır.
Sistem bu yöntemi reddederse (root yetkisi yoksa, periyot 100 µs'den kısaysa veya
`cpuset` ayarı uymuyorsa) test nedenini yazıp atlanır.

### Bir sonraki uyanma anı nasıl belirlenir?

Döngüler `t + 1 ms`'de çalışır, `t + çalışma süresi + 1 ms`'de değil: periyot, işin
bittiği ana değil, önceki **planlanan** ana eklenir. Örneğin 1 ms periyotta 200
µs süren bir iş için:

| Döngü | Burada: `t + periyot` | `t + çalışma + periyot` olsaydı |
|---|---|---|
| 1 | 0 µs | 0 µs |
| 2 | 1000 µs | 1200 µs |
| 3 | 2000 µs | 2400 µs |

Böylece gecikmeler birikmez: bir uyanma geç kalsa da sonraki kendi planlanan
anını hedefler. Döngü periyottan uzun sürerse sıradaki döngü beklemeden, geç
başlar. Bütün süresi geçmiş döngüler atlanır, sonradan art arda çalıştırılmaz.

Kural tüm yöntemlerde aynıdır. Linux yöntemleri kernel'e doğrudan mutlak zamanı
verir (`TIMER_ABSTIME`). Windows yöntemleri süre ister; bu süre her seferinde
planlanan andan yeniden hesaplandığı için orada da kayma olmaz.

## İletişim yöntemleri

| Yöntem | Mekanizma | Kimler arasında çalışır |
|---|---|---|
| `spin` | ortak tampon, alıcı sürekli yoklayarak bekler; alt sınırı verir, bir CPU'yu tamamen meşgul eder | thread, process |
| `sem` | ortak tampon, alıcı POSIX semaforunda bekler | thread, process |
| `mq` | POSIX mesaj kuyruğu (veriyi kernel kopyalar) | thread, process |
| `cv` | ortak tampon, `std::mutex` ve `std::condition_variable` | thread |
| `pcv` | aynısı, process'ler arasında paylaşılan `pthread_mutex_t` ve `pthread_cond_t` ile | thread, process |

C++ kütüphanesinde process'ler arasında çalışan bir bekleme mekanizması yoktur;
orada kullanılacak condition variable `pcv`'dir. Ona geçmenin maliyeti için `cv`
ile `pcv`'yi, process sınırının maliyeti için `pcv`'nin intra ve inter
sonuçlarını karşılaştırın.

Bu sayıların göstermediği bir nokta: ne `std::mutex`'te ne de `pcv`'nin
mutex'inde priority inheritance vardır. Mutex'i tutan düşük öncelikli bir thread,
başkaları onu CPU'dan uzak tuttuğu sürece yüksek öncelikli bir thread'i
bekletebilir. `pthread_mutex_t` için `PTHREAD_PRIO_INHERIT` ayarlanabilir.

Yeni bir yöntem eklemek için `src/transport.cc` içinde `Send()` ve `Receive()`
fonksiyonları olan bir sınıf yazın ve aynı dosyadaki tabloya bir satır ekleyin.

## Yerleşim ve karşılaştırma

| Yerleşim | `cpus` sütunu | Ne ölçer |
|---|---|---|
| `split` | `1,2` | her tarafa bir CPU: başka bir CPU'yu uyandırmanın maliyeti. Adres alanı değişmediği için intra ve inter genelde birbirine yakındır |
| `same` | `1,1` | iki tarafa tek CPU: context switch maliyeti; process sınırının etkisi burada görünür. `spin` için kullanılmaz |

Çıktının sonunda intra ve inter yan yana verilir. İkisi beş tur boyunca sırayla
çalışır; `difference`, bu turlardaki inter eksi intra farkının aralığıdır. Aralık
sıfırı içeriyorsa ölçülebilir bir fark yoktur.

## Durum

| Platform | Durum |
|---|---|
| Linux x86-64, ARM64 | emüle edilen sanal makinelerde (QEMU) çalışıyor; son sürüm yalnızca x86-64'te çalıştırıldı, ARM64'te derlendi; **gerçek donanımda henüz ölçüm yok** |
| Xenomai 3 (Cobalt) | aynı kaynak kod; **henüz derlenmedi ve çalıştırılmadı**. `cv` yok: onda beklemek gerçek zamanlı ortamdan çıkmaya yol açar |
| VxWorks RTP | platform kodu API'ye göre yazıldı; **henüz derlenmedi ve çalıştırılmadı** |
| Windows | yalnızca test programını denemek için çalıştırıldı; `mq` ve `pcv` yok |

## Çalıştırma

Proje C++17 ile derlenir; bunu destekleyen bir derleyici gerekir.

    cmake -S . -B build && cmake --build build
    sudo ./build/ipcbench --periods 1000,5000 --csv idle.csv
    sudo ./build/ipcbench --periods 1000,5000 --load 4 --csv load.csv

`--help` tüm seçenekleri listeler. Varsayılan çalıştırma yaklaşık 13 dakika sürer
ve yöntemleri karşılaştırmak içindir. En kötü durumu değerlendirmek için
seçtiğiniz yöntemi yük altında saatlerce çalıştırın:

    sudo ./build/ipcbench --scopes inter --transports sem --sizes 64 --periods 1000 --load 4 --duration 14400

O zaman bile max, *gözlenen* en kötü durumdur; garanti edilmiş bir üst sınır
değildir. `NOT-RT` ile işaretlenen satırlar (CSV'de `rt_ok=0`) istedikleri
önceliği veya CPU'yu alamamıştır; bu satırları dikkate almayın.

## Stres altında test

En kötü gecikmeler çoğunlukla sistem yük altındayken ortaya çıkar. `--load N`
yalnızca bellek kopyalayan N thread açar; hızlı kontrol için yeterlidir ama disk,
ağ, kesme ve çekirdek kilitlerini zorlamaz. Asıl test için Linux'ta `stress-ng` ve
`hackbench` kullanın:

| Yük | Örnek | Zorladığı yer |
|---|---|---|
| Bellek, önbellek | `--load 4` veya `stress-ng --cache 2 --vm 2 --vm-bytes 512M` | paylaşılan önbellek ve bellek yolu |
| Kesme, context switch | `stress-ng --timer 2 --switch 4` | kesme işleme, scheduler |
| Süreçler arası trafik | `hackbench` (`rt-tests` paketinde) | scheduler ve çekirdek kilitleri |
| Disk | `stress-ng --hdd 2` | sürücüler, kesmeler |
| Ağ | başka bir makineden `iperf3` | ağ kesmeleri |
| Kendi uygulamanız | gerçek iş yükü | en temsili sonuç |

1. **Yüksüz ölçün**: karşılaştırma için temel değer.
2. **Yükleri tek tek deneyin**, 5-10'ar dakika: `wake` veya `rtt`'yi hangisi
   bozuyor?
3. **Hepsini birlikte, saatlerce çalıştırın**: max ve miss için asıl sonuç budur.

Üçüncü adım için, iki ayrı terminalde (`--duration` test başınadır; burada `timer`
ve `inter` birer saat sürer):

    stress-ng --cache 2 --vm 2 --vm-bytes 512M --timer 2 --switch 4 --hdd 1 --timeout 3h
    sudo ./build/ipcbench --scopes timer,inter --timers nanosleep --transports sem --placements split --sizes 64 --periods 1000 --duration 3600 --csv load.csv

- Yük normal öncelikte çalışmalı. `SCHED_FIFO` verilirse gecikme değil, öncelik
  çakışması ölçülür.
- Yükü bir serbest, bir de ölçülen CPU'lara sabitlenmiş olarak deneyin
  (`taskset -c 1,2 stress-ng ...`). `isolcpus` kullanılıyorsa serbest yük o
  CPU'lara uğramaz; gerçek kullanımınız böyle değilse sonuç fazla iyimser olur.
- Aynı yük altında `scripts/compare_cyclictest.sh`'i de çalıştırın. `wake` orada
  da yükseliyorsa sorun iletişimde değil, sistemdedir.
- İşlemci sıcaklığını izleyin; uzun yükte yavaşlaması gecikmeyi artırabilir.
- `--vm-bytes`'ı belleğe göre seçin. `--hdd` diske yoğun yazar.

## Sonuçları okuma

Çıktının başında ölçümün koşulları yazar: tarih, işletim sistemi, işlemci,
gecikmeyi etkileyen ayarlar ve kullanılan seçenekler. Program bunları kendisi
ekler; VxWorks'te sürümü ve kartı elle not edin. CSV'de bu satırlar `#` ile
başlar, okurken atlayın (pandas'ta `comment="#"`).

Her satır bir testin bir ölçümüdür; süreler mikrosaniyedir (CSV'de
nanosaniye). Windows'ta alınmış örnek satırlar:

     period scope  cpus  via     bytes metric        p50       p99     p99.9       max  misses
          0 intra  1,2   sem        64 rtt          3.90      4.32      8.13   2479.20       0
       1000 timer  1     hires       0 wake       221.18    622.59    827.39    893.30       0
       1000 intra  1,2   sem        64 rtt         21.38     33.79    162.81    987.20       3
       1000 intra  1,2   sem        64 cycle      196.61    536.58   1007.62   1042.20       3

| Sütun | Anlamı |
|---|---|
| `period` | döngünün kaç µs'de bir tekrarlandığı; `--periods` ile verilir, aynı zamanda deadline'dır. `0`: ara vermeden |
| `scope` | `timer`: yalnızca uyanma, mesaj yok; `intra`: thread'ler arası; `inter`: process'ler arası |
| `cpus` | gönderenin ve karşı tarafın CPU'su |
| `via`, `bytes` | iletişim yöntemi (`timer` satırlarında zamanlayıcı yöntemi) ve mesaj boyutu |
| `metric` | yukarıdaki ölçümlerden hangisi olduğu |
| `p50` | tipik değer: ölçümlerin yarısı bundan büyük değildir |
| `p99`, `p99.9` | ölçümlerin %99'u ve %99,9'u bundan büyük değildir |
| `max` | gözlenen en kötü değer |
| `misses` | zamanında bitmeyen döngü sayısı ([ayrıntı](#misses-neyi-kaçırıyoruz)); aynı testin her satırında tekrarlanır, toplamayın |

Örnek satırlar şöyle okunur:

- **`timer` / `wake`**: thread 1 ms'de bir uyanmak istemiş, tipik olarak 221 µs,
  en kötü durumda 893 µs geç uyanmıştır. Gecikme 1000 µs'yi aşmadığı için miss
  yoktur.
- **`cycle`**: max 1042 µs, 1000 µs'lik periyodu aşar; 3 miss vardır. p50'ye
  (197 µs) bakarak bu sorun görülmez.
- **`period` 0 ve 1000**: aynı yöntemin `rtt` p50 değeri 3,9 µs'den 21,4 µs'ye
  çıkar. Olası neden, beklerken CPU'nun uyku durumuna geçmesi ve önbelleğin
  soğumasıdır. `0` yöntemin en hızlı halini gösterir; sisteminiz periyodik
  çalışacaksa kendi periyodunuzdaki satırlara bakın. `0` satırlarında `misses`
  hep 0'dır ve bir anlam taşımaz.

### misses: neyi kaçırıyoruz?

Kaçırılan şey mesaj değil, **deadline**'dır, yani döngünün bitmesi gereken son an.
Mesajlar kaybolmaz, yalnızca geç kalır; bir mesaj hiç ulaşmazsa test `FAILED` olur.

Her döngünün, bir sonraki döngünün planlanan başlangıcına kadar bitmesi gerekir. 1
ms periyotta bu, planlanan uyanmadan sonra 1000 µs demektir. İki durum miss
sayılır:

1. **Döngü geç bitti**: `cycle` periyottan uzun sürdü. Neden geç uyanma, yavaş
   mesajlaşma veya ikisi birden olabilir. `timer` testinde mesaj olmadığından
   yalnızca uyanmanın bir periyottan fazla gecikmesi sayılır.
2. **Döngü hiç başlayamadı**: önceki gecikme, bu döngünün bütün süresini de
   kapladı. Bunlar CSV'de ayrıca `skipped_cycles` sütununda yazar.

Tek bir gecikme bu yüzden birden fazla miss üretebilir. Örnek: periyot 1000 µs,
ilk döngü 2500 µs'de bitiyor.

| Döngü | Çalışması gereken aralık | Ne oldu | Miss |
|---|---|---|---|
| 1 | 0-1000 µs | 2500 µs'de bitti | evet, geç bitti |
| 2 | 1000-2000 µs | süresi 1. döngü sürerken geçti | evet, hiç başlamadı |
| 3 | 2000-3000 µs | 500 µs geç başladı, 2520 µs'de bitti | hayır, zamanında bitti |

Sonuç 2 miss, 1 `skipped_cycles`'tır. Gerçek bir sistemde miss, örneğin bir motor
komutunun geç verilmesi veya bir sensörün o turda okunmaması demektir. Ne kadarının
kabul edilebilir olduğu uygulamaya bağlıdır: katı gerçek zamanlı bir sistemde
tek bir miss bile hatadır.

- Oranı bulmak için CSV'de `deadline_misses / (count + skipped_cycles)` hesaplayın.
  Örneğin 2000 döngüde 3 miss %0,15'tir.
- **0, hiç miss olmayacağı anlamına gelmez**; yalnızca bu test süresince
  görülmediğini söyler. Kısa testler nadir miss'leri kaçırır.
- Testte asıl iş yapılmaz. Uygulamanızın hesapları da aynı periyoda sığmak
  zorunda olduğu için gerçek sistemde miss daha sık olabilir.
- `period` 0 ise deadline yoktur, `misses` hep 0 yazar.

Bir sonucu değerlendirirken:

1. `NOT-RT` işaretli satırları eleyin.
2. `misses` 0 mı ve `cycle` max değeri periyodun ne kadar altında, bakın. Aradaki
   pay, döngüde yapılacak asıl işe kalan süredir.
3. `cycle` yüksekse nedenini ayırın: `wake` yüksekse sorun zamanlayıcı ve sistem
   ayarlarında, `rtt` yüksekse iletişimdedir.
4. Kısa testlerin p99.9 ve max değerlerine güvenmeyin: 1 ms periyotla 2 saniyede
   yalnızca 2000 ölçüm yapılır, p99.9'u bunların en kötü birkaçı belirler.

Windows ölçümlerinde 1 ms'lik döngüde asıl gecikme iletişimden değil
zamanlayıcıdan geldi: `sem` için uyanma tipik olarak 140-175 µs geç, gidiş-dönüş
ise 8-23 µs'ydi; miss'lerin asıl nedeni geç uyanmaydı. Hedef sistemde bu oran
farklı olabilir; `wake` ve `rtt`'yi orada karşılaştırın.

Windows sonuçlarının ayrıntılı incelemesi ve test süresinin etkisi:
[results/windows.md](results/windows.md).

Örnekteki değerler Windows zamanlayıcısını yansıtır ve 2 saniyelik testlerden
gelir; hedef sistemin gerçek zamanlı davranışını göstermez.

## Optimizasyon teknikleri

Amaç yalnızca hız değil, gecikmenin öngörülebilir olması ve ölçümün kendisini
bozmamasıdır. Tekniklerin tek tek ne kazandırdığı ölçülmedi.

**Mesajlaşma** (`src/transport.cc`, `src/transport.h`)

| Teknik | Neden |
|---|---|
| Ortak bellek (`spin`, `sem`, `pcv`) | veri kernel'den geçmez; kernel yalnızca bekleyeni uyandırır |
| `spin`'de kilit yerine `std::atomic`, `acquire`/`release` sıralaması | veri doğru sırada görünür, gereğinden güçlü bellek bariyeri kullanılmaz |
| Verileri 128 bayta hizalama (`alignas(128)`) | iki CPU aynı önbellek satırı için çekişmez (false sharing) |
| Yoklarken `pause` / `yield` komutu | bekleyen çekirdek işlemciyi daha az zorlar, döngüden daha çabuk çıkar |
| Zaman aşımını her yoklamada değil, 4 milyonda bir denetleme | saat okumak yoklamayı yavaşlatmaz |
| `cv` ve `pcv`'de mutex bırakıldıktan sonra `notify` | uyanan taraf hemen mutex'te beklemeye düşmez |
| Sinyal türlerini şablonla (`template`) seçme | derleyici kopyalama ve sinyal kodunu satır içine alabilir |

**Gerçek zamanlı çalışma** (`src/plat_posix.cc`, `src/plat_win32.cc`)

| Teknik | Neden |
|---|---|
| `SCHED_FIFO` (Windows'ta en yüksek normal thread önceliği) | sıradan işler ölçülen thread'i kesemez |
| Thread'i CPU'ya sabitleme | çekirdek değiştirme ve soğuk önbellek maliyeti olmaz |
| `mlockall` (Linux, Xenomai, VxWorks) | bellek diske atılmaz, sayfa hatası gecikme eklemez |
| `/dev/cpu_dma_latency` = 0 (Linux) | CPU derin uykuya geçmez, daha çabuk uyanır |
| Mutlak zamana kadar uyuma | gecikmeler birikmez, periyot kaymaz |
| `hybrid`: erken uyan, kalanını yokla | uyanma gecikmesinin çoğunu gizler, bedeli CPU'dur |

**Ölçüm** (`src/hist.h`, `src/main.cc`)

| Teknik | Neden |
|---|---|
| Sabit boyutlu logaritmik histogram | test ne kadar sürerse sürsün yaklaşık 58 KB; ekleme sabit sürelidir, yüzdelik hatası en fazla %0,8 |
| Döngü içinde bellek ayırmama ve ekrana yazmama | `malloc` ve G/Ç gecikmesi sonuca karışmaz |
| Kaydı `done` zamanı okunduktan sonra yapma | istatistik hesabı ölçülen süreye girmez |
| Her turun ilk 100 ms'sini (en az 10 periyot) atma | ilk çalışmanın soğuk önbelleği sonucu bozmaz |
| Intra ve inter'i sırayla, dönüşümlü çalıştırma | sıcaklık ve frekans değişimi ikisini de aynı etkiler |

**Bilerek yapılmayanlar**: `-march=native`, LTO ve huge page kullanılmaz. Mesajlar
ortak bellekte de kopyalanır (gönderirken ve alırken birer kez); mesajı doğrudan
ortak bellekte oluşturan bir uygulama büyük mesajlarda daha hızlı olabilir.

## Kod stili

Kod [Google C++ Stil Rehberi](https://google.github.io/styleguide/cppguide.html)'ne
uyar. Bu nedenle C++ exception'ları kullanılmaz: başarısız olabilecek her şey
`false`, `nullptr` veya `std::nullopt` döndürür. Biçimlendirmek için:
`clang-format -i src/*.cc src/*.h`.

## Platform ayarları

**Tümü**: `--cpus A,B` iki ayrı fiziksel çekirdek olmalı, aynı çekirdeğin
hyperthread'leri olmamalıdır; ideal olarak bu çekirdekler izole edilir. Tek CPU'lu
sistemde `--cpus 0,0` kullanın; bu durumda yalnızca `same` yerleşimi çalışır.

**Linux**: PREEMPT_RT kernel kullanın, root olarak çalıştırın, sistemi
`isolcpus=1,2 nohz_full=1,2 rcu_nocbs=1,2` ile başlatın, `performance`
governor'ını seçin ve `sysctl kernel.sched_rt_runtime_us=-1` ayarını yapın. Bu son
ayar yapılmazsa RT throttling, CPU'yu sürekli meşgul eden testleri (`spin` veya
tek CPU'da `--periods 0`) duraklatır. İşiniz bitince ayarı geri alın. Root
olmadan, `/proc/sys/fs/mqueue/msgsize_max` yükseltilmedikçe 8192 bayttan büyük
`mq` mesajları başarısız olur.

**Xenomai**: `-DXENO_CONFIG=/usr/xenomai/bin/xeno-config` ile yapılandırın.
Çalışma sırasında, ölçülen thread'ler için `/proc/xenomai/sched/stat` içindeki MSW
sütunu sürekli artmamalıdır; artıyorsa thread'ler gerçek zamanlı ortamdan
çıkıyordur.

**VxWorks**: `src/main.cc`, `src/transport.cc` ve `src/plat_posix.cc` dosyalarını
RTP olarak derleyin. Bu klasör include yolunda olmalı (`-I.`); kernel imajında da
POSIX semaforları, mesaj kuyrukları, paylaşımlı bellek ve POSIX thread scheduler
bulunmalıdır. 1 ms'lik periyot için sistem saat hızı en az 1000 Hz olmalıdır.
Programın yazdırdığı saat adımını (clock step) kontrol edin: tick süresine
eşitse, `plat::NowNs()` bir donanım zaman damgası okuyana kadar `oneway` ve `rtt`
anlamsızdır. Orada POSIX öncelikleri genelde 255'e kadar çıkar; bu yüzden
varsayılan 80 yerine `--prio 200` daha iyi bir seçimdir.
