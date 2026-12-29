# Windows sonuçlarının incelemesi

Windows bu projenin hedefi değildir; buradaki sayılar aracı denemek ve sonuçların
nasıl okunacağını göstermek içindir. Hedef sistemin gerçek zamanlı davranışı
hakkında bilgi vermez.

- **Makine**: Intel Core i7-14700, Windows 10 LTSC 2021 (19044). CPU 1 ve 2 ayrı
  fiziksel çekirdeklerdir. Ek yük (`--load`) yoktu, ama bilgisayar ölçüm
  sırasında kullanılıyordu.
- **Ana ölçüm**: [windows_5min.txt](windows_5min.txt), 29.12.2026, test başına 5
  dakika. 1 ms periyotta test başına yaklaşık 300.000 ölçüm.
- **Diğer ölçümler**: [cpp17.txt](cpp17.txt) (28.12.2026, 2'şer saniye) ve
  [windows_timer.txt](windows_timer.txt) (29.12.2026, yalnızca zamanlayıcı, 1 ve 5
  ms, 20'şer saniye).

Aşağıda aksi yazmadıkça süreler µs, sayılar 5 dakikalık ölçümdendir.

## Özet

1. **Miss'ler iletişimden değil, geç uyanmadan geliyor.** 1 ms'lik testlerde en
   uzun gidiş-dönüş 670 µs, en uzun uyanma gecikmesi 15.422 µs.
2. **Bu makine 1 ms'lik deadline'ı garanti edemez.** Uyuyarak bekleyen 12 testin
   11'inde miss var.
3. **En hızlı bekleyen yöntem `sem`**: gidiş-dönüş tipik olarak 8-23 µs. `cv` ondan
   %13-53 daha yavaş. `spin` 0,3 µs ile çok daha hızlı, ama bir CPU'yu kaplar.
4. **Process sınırının maliyeti küçük**: `sem` için tek CPU'da 2-3 µs, iki CPU'da
   ölçülemeyecek kadar az.
5. **2 saniyelik ölçüm p50 için yeterliydi, miss ve max için yanıltıcıydı.**

## İletişim (1 ms periyot)

| Yöntem | CPU | Kapsam | `rtt` p50 | p99 | p99.9 | max |
|---|---|---|---|---|---|---|
| `spin` | 1,2 | intra | 0,3 | 11,5 | 14,8 | 72 |
| `spin` | 1,2 | inter | 0,3 | 1,1 | 13,3 | 151 |
| `sem` | 1,2 | intra | 22,9 | 38,9 | 68,1 | 101 |
| `sem` | 1,2 | inter | 22,5 | 40,7 | 66,6 | 670 |
| `sem` | 1,1 | intra | 8,3 | 10,3 | 16,1 | 83 |
| `sem` | 1,1 | inter | 10,3 | 41,2 | 50,2 | 116 |
| `cv` | 1,2 | intra | 26,0 | 48,1 | 68,1 | 134 |
| `cv` | 1,1 | intra | 12,6 | 45,3 | 56,6 | 523 |

- **Tek CPU iki CPU'dan hızlı**: `sem` 8 µs'ye karşı 23 µs. Bekleyen başka bir
  CPU'yu uyandırmak, aynı CPU'da thread değiştirmekten pahalıdır.
- **Ara vermeden çalışınca (`period` 0) süreler 6-8 kat kısalır**: `sem` 1,2 için
  3,9 µs, 1,1 için 1,0 µs. 1 ms beklerken CPU'nun uyku durumuna geçmesi ve
  önbelleğin soğuması olası nedenlerdir. Periyodik bir sistem için 1 ms satırları
  geçerlidir.

## Intra ve inter farkı

`difference`, 5 turdaki inter eksi intra farkının aralığıdır. Aralık sıfırı
içeriyorsa fark ölçülememiştir.

| Yöntem, CPU | 1 ms | ara vermeden |
|---|---|---|
| `spin` 1,2 | 0,00 .. 0,00 | 0,00 .. 0,00 |
| `sem` 1,2 | -0,77 .. +0,26 | -0,10 .. -0,10 |
| `sem` 1,1 | **+1,86 .. +2,72** | **+0,20 .. +0,30** |

Tek CPU'da her mesaj adres alanını değiştirir, maliyet burada görünür. İki CPU'da
değişmez. 0,10 µs'lik farklar saat adımı kadardır (100 ns), anlam taşımaz.

`max intra` ve `max inter` değerlerini bu amaçla karşılaştırmayın; ikisi de tek
birer olaydır. `sem` 1,2 intra için max, 2 saniyelik ölçümde 987 µs, 5 dakikalıkta
101 µs çıktı.

## Miss'ler nereden geliyor?

| 1 ms testi | miss | oran | en uzun uyanma gecikmesi | en uzun `rtt` |
|---|---|---|---|---|
| `spin` 1,2 intra | 17 | %0,006 | 15.422 | 72 |
| `spin` 1,2 inter | 0 | 0 | 988 | 151 |
| `sem` 1,2 intra | 186 | %0,06 | 3561 | 101 |
| `sem` 1,2 inter | 134 | %0,04 | 3791 | 670 |
| `sem` 1,1 intra | 624 | %0,21 | 3661 | 83 |
| `sem` 1,1 inter | 380 | %0,13 | 5398 | 116 |
| `cv` 1,2 intra | 355 | %0,12 | 6692 | 134 |
| `cv` 1,1 intra | 720 | %0,24 | 6905 | 523 |

- **Hiçbir gidiş-dönüş tek başına 1000 µs'yi aşmadı.** Miss'i belirleyen geç
  uyanmadır.
- **Bu yüzden miss sayısı yöntemleri karşılaştırmaz.** Bütün bu testler aynı
  zamanlayıcıyla (`hires`) uyanır. `cv`'nin `sem`'den çok miss vermesi, o 5
  dakikada sistemin daha çok araya girdiğini gösterir. Aynı nedenle `cycle` yerine
  `rtt`'yi karşılaştırın.
- **Tek olay çok miss üretebilir.** `spin` intra'daki 17 miss'in 14'ü hiç
  başlayamayan döngülerdir; 15,4 ms'lik tek bir gecikme bunları açıklar.
- Gecikmelere hangi programın veya sürücünün yol açtığı araştırılmadı.

## Zamanlayıcı yöntemleri (1 ms, mesajlaşma yok)

| Yöntem | p50 | p99 | p99.9 | max | miss | oran |
|---|---|---|---|---|---|---|
| `hires` (varsayılan) | 229 | 541 | 1028 | 3613 | 342 | %0,11 |
| `waitable` | 471 | 987 | 1024 | 1498 | 1114 | %0,37 |
| `sleep` | 995 | 1991 | 2015 | 3945 | 148.156 | %49 |
| `hybrid` | 0,0 | 0,1 | 74 | 3165 | 130 | %0,04 |
| `spin` | 0,0 | 0,0 | 14 | 79 | 0 | 0 |

- **`sleep` 1 ms'lik döngü için kullanılamaz**: döngülerin yarısı deadline'ı kaçırır.
- **`hires` uyuyan yöntemlerin en iyisi**, ama 1000 döngüde yaklaşık 1 kez
  kaçırır. 5 ms'de `waitable` ile benzerdir (20 saniyelik ölçüm).
- **`hybrid` tipik gecikmeyi sıfıra indirir ama en kötü durumu düzeltmez.** 600 µs
  erken uyanıp kalanı yoklar; uyanma daha da gecikirse yapabileceği bir şey yoktur.
  1 ms periyotta bir CPU'nun yaklaşık %40'ını harcar (tahmin, ölçülmedi).
- **`spin` hiç miss vermedi**, ama bir CPU'yu tamamen kaplar. 79 µs'lik max bir
  garanti değildir: ara vermeden çalışan `spin` mesaj testlerinde 2,5 ms'ye varan
  gecikme görüldü.

## Testler kaç kere çalıştı, süre yeterli mi?

Her test bir kez, 5 dakika çalıştı. Intra ve inter'i olan yöntemler (`spin`, `sem`)
bu süreyi dönüşümlü 5 tura böler (tur başına 60 saniye); `timer` ve `cv` tek
turdur. Her turun ilk 100 ms'si ısınma sayılır ve atılır.

Aynı `sem` ve `hires` testleri farklı sürelerle çalıştırıldığında:

| 1 ms testi | p50: 2 s / 60 s / 5 dk | miss oranı: 2 s / 60 s / 5 dk |
|---|---|---|
| `hires` `wake` | 188-243 / 252 / 229 | 10 testin 9'unda 0 / %0,003 / %0,11 |
| `sem` 1,2 intra `rtt` | 21-24 / 24 / 23 | hep 0 / %0,003 / %0,06 |
| `sem` 1,2 inter `rtt` | 18-23 / 23 / 23 | hep 0 / %0,01 / %0,04 |
| `sem` 1,1 intra `rtt` | 7,6-7,8 / 7,6 / 8,3 | hep 0 / %0,005 / %0,21 |
| `sem` 1,1 inter `rtt` | 7,1-9,4 / 9,0 / 10,3 | 10 testin 9'unda 0 / %0,015 / %0,13 |

(2 saniyelik sütun 10 tekrarın aralığıdır.)

- **p50 her sürede benzer.** Yöntem karşılaştırmak için varsayılan 10 saniye yeter.
- **Miss oranı süreyle sabitlenmedi, 5 dakikada 60 saniyeliğin 4-40 katı çıktı.**
  Bu, gecikmelerin eşit dağılmadığını, sistemin durumuna göre kümelendiğini
  gösterir. Tek bir uzun test bile başka bir saatte farklı sonuç verebilir.
- **5 dakika da max için kesin değildir.** Hedef sistemde max ve miss için yük
  altında, saatlerce ve birden fazla kez ölçün.

## Ölçümleri tekrarlama

    ipcbench --periods 0,1000 --sizes 64 --duration 300 --csv results/windows_5min.csv
    ipcbench --scopes timer --periods 1000,5000 --duration 20 --csv results/windows_timer.csv

İlki yaklaşık 1 saat 45 dakika sürer.
