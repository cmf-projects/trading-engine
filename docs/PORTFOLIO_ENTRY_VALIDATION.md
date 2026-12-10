# Проверка портфельного входа в торговом движке

Рабочее дерево `trading-engine` на базе `e7d390c` (`dev`). Реализованы `entry_allocation`,
учёт IOC и Fill по инструментам, прогноз единого фьючерсного хеджа, политики `episode` и
`rebalance`, журналы и тестовые сценарии. Старый ключ `staged_entry` поддерживается при загрузке,
а в эффективном TOML сохраняется `entry_allocation`. Соседние репозитории на момент прогона
были на `6839764` (`backtest-engine`) и `deb80da` (`wire-engine`). SHA-256 бинарника venue
`298f4b94c0170e65a066142d2080358fb16cbdaf2ced6f15f75996fbf3d02729`.

## Управляемые проверки

- `RunFeed → IOC → Fill` набирает 60 Call A и дважды по 20 Call B. Сценарий проверяет
  приоритет хеджа после подтверждённых покупок, повтор Fill и запрет повторной покупки
  после Cancel без новой котировки. В финальном окне проверены недоступный bid B,
  частичная продажа A, поздний Fill B, корректировка и полное снятие хеджа.
  Обычный `End` сохраняет 60 A и 40 B, а прерванное закрытие возвращает ошибку со сводкой
  на 45 A и 40 B.
- Модульные проверки покрывают частичный Fill и Cancel по инструменту, ответ с чужим
  `component_id`, сохранение исходного горизонта, выход по `iv_gap`, независимые Call и Put
  одного страйка, добровольную продажу, повторный выбор после продажи для замены,
  буфер, комиссии и обязательное закрытие после продлённого удержания.
- Прогноз сверяется с одноногой моделью для трёх методов. Проверены компенсация дельт Call и Put,
  сохранение положительной гаммы, ненулевой начальный фьючерсный остаток и масштабирование ног.
  Ручное сравнение использует Monte Carlo с `seed = 42`, одним путём и двумя плановыми
  ребалансировками. Одноногие стохастические оценки сравниваются с абсолютным допуском `1e-12`.

CTest в Release прошёл 29 из 29, включая `compare_hedge_replay`.

## Матрица XEUR с лимитом 100

Полная поставка FCEU/EUCO за 9 марта — 8 апреля 2026 г. из `data-xeur/june/fut` и
`data-xeur/june/opt` относительно корня venue. Во всех прогонах выход `iv_gap`.
Для `portfolio` используется `episode`. Шаг 500 мс, задержка данных 100 мс, задержка
исполнения 30 мс, `impact_lambda = "1e-15"`. Горизонт 259 200 с, `rv_bars = 15`, SVI с
греками `effective` и динамикой `train` с чистого prior. Полоса динамическая
(`fixed`, `hedge_band = 0`, `hedge_cost_ticks = 1`, `hedge_multiple = 12`).
Сетка 14 400 с, 1000 путей Monte Carlo, seed 42. Множители и FX равны единице,
комиссии нулевые, валюта PnL — QUOTE. Остальные значения из [engine-june.toml](../options/engine-june.toml).

Во всех восьми прогонах по одному эпизоду. Время набора отсчитывается от первого Fill покупки
до первого тика с 100 одновременно удерживаемыми контрактами. Состав на цели совпал с опционным
остатком на `End`. Фьючерсный оборот равен сумме абсолютных исполненных лотов. Стоимость
измерена относительно `decision_mid` с учётом стороны, множителя, FX и комиссии.

| Режим | До 100, с | Ноги на цели и End | Фьючерс на End | Оборот фьючерса | Издержки хеджа | Реализованный PnL | PnL по mid | PnL закрытия | Тики | Прогон, с |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| [staged-off](../dump/portfolio-entry-validation/staged-off/dump/staged-off/1/summary.txt) | 2726.5 | 100 P 1,1650 | +43 | 615 | 0.05215 | 0.593965 | -0.23985 | — | 3048875 | 490.2 |
| [staged-analytical](../dump/portfolio-entry-validation/staged-analytical/dump/staged-analytical/1/summary.txt) | 93.5 | 100 C 1,1675 | -53 | 671 | 0.05285 | 0.117548 | -0.08135 | — | 3048875 | 494.5 |
| [staged-fast_monte_carlo](../dump/portfolio-entry-validation/staged-fast_monte_carlo/dump/staged-fast_monte_carlo/1/summary.txt) | 93.5 | 100 C 1,1675 | -53 | 671 | 0.05285 | 0.117548 | -0.08135 | — | 3048875 | 488.6 |
| [staged-monte_carlo](../dump/portfolio-entry-validation/staged-monte_carlo/dump/staged-monte_carlo/1/summary.txt) | 93.5 | 100 C 1,1675 | -53 | 671 | 0.05285 | 0.117548 | -0.08135 | — | 3048875 | 509.5 |
| [portfolio-off](../dump/portfolio-entry-validation/portfolio-off/dump/portfolio-off/1/summary.txt) | 177.0 | 60 C 1,1650; 40 P 1,1650 | -17 | 613 | 0.05195 | 0.22573 | -0.08695 | — | 3048875 | 505.6 |
| [portfolio-analytical](../dump/portfolio-entry-validation/portfolio-analytical/dump/portfolio-analytical/1/summary.txt) | 67.0 | 20 C 1,1650; 40 C 1,1675; 40 P 1,1650 | -15 | 637 | 0.05135 | 0.256261 | -0.12085 | — | 3048875 | 517.8 |
| [portfolio-fast_monte_carlo](../dump/portfolio-entry-validation/portfolio-fast_monte_carlo/dump/portfolio-fast_monte_carlo/1/summary.txt) | 67.0 | 20 C 1,1650; 40 C 1,1675; 40 P 1,1650 | -15 | 637 | 0.05135 | 0.256261 | -0.12085 | — | 3048875 | 497.6 |
| [portfolio-monte_carlo](../dump/portfolio-entry-validation/portfolio-monte_carlo/dump/portfolio-monte_carlo/1/summary.txt) | 67.0 | 20 C 1,1650; 40 C 1,1675; 40 P 1,1650 | -15 | 637 | 0.05135 | 0.256261 | -0.12085 | — | 3048875 | 509.1 |

Во всех восьми прогонах пропущенных `decision_mid` по фьючерсам было 0. На `End` глубины
последних доступных сторон не хватило для полной гипотетической ликвидации. Символ «—»
соответствует признаку недоступной оценки в сводке. Подписанные суммы исполнений совпали
с остатками каждого инструмента.

### Контроль совместимости staged

Все четыре запуска `staged` повторили исходный контроль на 3 048 875 тиках. Каждый набрал
100 контрактов пятью покупками по 20. При отключённом прогнозе это Put 1,1650 за 45 мин
26,5 с. При каждом включённом методе это Call 1,1675 за 93,5 с.

При выключенном прогнозе журналы заявок и все 522 Fill совпали для `staged_entry = true`,
`entry_allocation = "staged"` и повторной загрузки `config.toml`, включая время решения,
порядок, цену и объём. Они также совпали с сохранённым прогоном бинарника до правок при
отключённом прогнозе. [Старый TOML](../dump/portfolio-entry-validation/staged-legacy/engine.toml) ·
[Явный режим](../dump/portfolio-entry-validation/staged-off/engine.toml) ·
[Повтор из эффективного TOML](../dump/portfolio-entry-validation/staged-effective/engine.toml).

Парный fast Monte Carlo повторно прогнан после изменения общего правила остановки выборки.
Журналы заявок и Fill совпали с первой матрицей. [Повтор](../dump/portfolio-entry-validation/portfolio-fast_monte_carlo-paired/result.json)

## Эксперимент с лимитом 20

Во всех вариантах `entry_allocation = "portfolio"`, `exit_mode = "hold_vs_close"`,
`holding_seconds = 3600`, метод `analytical` и сетка 14 400 с. Часы, задержки, SVI и полоса
хеджа совпадают с матрицей. Оба множителя равны 100 000 USD на единицу котировки,
FX равен 1. Комиссия составляет 0,30 USD за покупку или продажу EUCO и 0,30 USD за
каждую сделку FCEU, включая гипотетическое закрытие остатка. Источники масштаба и тарифа
[Eurex FCEU](https://www.eurex.com/ex-en/markets/fx/currency-pairs/EUR-USD-Futures-253790),
[Eurex EUCO](https://www.eurex.com/ex-en/markets/fx/currency-pairs/Options-on-EUR-USD-Futures-65496)
и [Eurex FX](https://www.eurex.com/fx/).

На каждом интервале политики стартуют с одного prior. Мартовский и апрельский срезы
хронологически не пересекаются между собой и входят в полную поставку. Локальная
поставка XEUR охватывает 9 марта — 8 апреля, поэтому проверка на другом периоде
за пределами всей поставки осталась открытой.

| Интервал | Политика | PnL закрытия, USD | Реализованный PnL | PnL по mid | Остаток | Оборот опц. / фьюч. | Доборы другого страйка | Продажи | Замены | Продажи без второй ноги | Тики | Прогон, с |
| --- | --- | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 09.03–08.04 | [full-episode](../dump/portfolio-entry-validation/full-episode/dump/full-episode/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 3048875 | 503.5 |
| 09.03–08.04 | [full-rebalance](../dump/portfolio-entry-validation/full-rebalance/dump/full-rebalance/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 3048875 | 501.3 |
| 09.03–08.04 | [full-rebalance-no-replacement](../dump/portfolio-entry-validation/full-rebalance-no-replacement/dump/full-rebalance-no-replacement/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 3048875 | 501.9 |
| 09.03–31.03 | [march-episode](../dump/portfolio-entry-validation/march-episode/dump/march-episode/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 2454900 | 364.4 |
| 09.03–31.03 | [march-rebalance](../dump/portfolio-entry-validation/march-rebalance/dump/march-rebalance/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 2454900 | 364.3 |
| 09.03–31.03 | [march-rebalance-no-replacement](../dump/portfolio-entry-validation/march-rebalance-no-replacement/dump/march-rebalance-no-replacement/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 2454900 | 361.8 |
| 01.04–08.04 | [april-episode](../dump/portfolio-entry-validation/april-episode/dump/april-episode/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 593975 | 138.5 |
| 01.04–08.04 | [april-rebalance](../dump/portfolio-entry-validation/april-rebalance/dump/april-rebalance/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 593975 | 122.4 |
| 01.04–08.04 | [april-rebalance-no-replacement](../dump/portfolio-entry-validation/april-rebalance-no-replacement/dump/april-rebalance-no-replacement/1/summary.txt) | 0 | 0 | 0 | пусто | 0 / 0 | 0 | 0 | 0 | 0 | 593975 | 129.8 |

На горизонте 3600 с с заданными комиссиями ни один из вариантов не получил Fill.
Реализованный PnL, PnL по mid и оценка закрытия равны нулю. Исполнение замен и продаж
проверено управляемыми сценариями. Для оценки вклада замены в исторический PnL нужен прогон
с исполненными сделками.

## Воспроизведение

Из корня `trading-engine`:

```bash
cmake -S . -B cmake-build-run -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_Python3=FALSE
cmake --build cmake-build-run -j 8
ctest --test-dir cmake-build-run --output-on-failure -j 8

out="$PWD/dump/portfolio-entry-replay"
python3 scripts/run_portfolio_entry_replay.py --listen cmake-build-run/listen --output "$out" --suite matrix
python3 scripts/run_portfolio_entry_replay.py --listen cmake-build-run/listen --output "$out" --suite policies
python3 scripts/run_portfolio_entry_replay.py --listen cmake-build-run/listen --output "$out" --suite holdout
python3 scripts/run_portfolio_entry_replay.py --listen cmake-build-run/listen --output "$out" --suite legacy
python3 scripts/run_portfolio_entry_replay.py --listen cmake-build-run/listen --output "$out" --suite effective \
    --effective-from "$out/staged-off/dump/staged-off/1/config.toml"
```

Сценарий запускает два C++ процесса. Сначала из соседнего репозитория
`CONFIG="$job/venue.toml" ./build/population_venue`, затем из корня `trading-engine`
`CONFIG="$job/engine.toml" ./cmake-build-run/listen`. Для ручного запуска укажи одинаковый
`uds_path` в обоих файлах, запусти venue в первом терминале и дождись сообщения
`waiting for engine...`. Команды запуска и сверку остатков реализует
[run_portfolio_entry_replay.py](../scripts/run_portfolio_entry_replay.py).

Артефакты проверки сохранены в [dump/portfolio-entry-validation](../dump/portfolio-entry-validation).
Для `<job>` входной конфиг лежит в `<job>/engine.toml`. Эффективный конфиг, сводка и исполнения
лежат в `<job>/dump/<job>/1/{config.toml,summary.txt,trades_train.tsv}`. В `<job>/result.json`
есть метрики, рассчитанные из этих файлов, а в `<job>/orders.log` — отправленные IOC и Fill.
Если стратегия торговала в режиме `portfolio`, дамп содержит `portfolio_orders.tsv` с ключом
решения для замен и отмен. Время прогона включает работу `listen` при параллельных экземплярах.


## Повторная проверка после ревью

Контроль взят из [первого прогона](../dump/portfolio-entry-validation). Повтор выполнен тем же
`population_venue` из `backtest-engine` на `6839764` и с прежними настройками. Бинарник
`listen` для повтора собран из текущего дерева на базе `e7d390c`. Его SHA-256
`e1a371ffd9de5b33885d48e4916afba9cc899a8af7deab95f7a3c98d0f28c259`.

### 1. Инвариантность аналитической оценки и масса вокруг порога

`AnalyticalSplitsCellsAtHedgeBoundary` сравнивает одиночный Call или Put с той же
позицией в пакете, куда добавлена двухногая альтернатива. До исправления у Call
ожидаемый оборот при ребалансировке менялся с 0,498563 до 0,400271 лота, у Put —
с 0,498801 до 0,400271 лота. Для двухногой альтернативы 0,75 Call + 0,25 Put
на одном страйке было 0,400271 вместо 0,499021 лота. Её эталон задаётся нормальной
вероятностью пересечения `Phi(d1) = 0,80` за один пересмотр. После исправления
начальная корректировка, стоимость ребалансировки и снятия совпали с эталонами
с абсолютным допуском `1e-7`. Диффузия ненулевая в обоих сценариях.
[Лог до исправления](../dump/portfolio-entry-review/hedge-before.log)

Команда — `ctest --test-dir cmake-build-run -R '^hedge_forecast$' --output-on-failure`.

### 2. Размер аналитической сетки

Портфель использует общую аналитическую сетку с границей ±7 накопленных стандартных
отклонений. Переходы с нулевым весом пропускаются. На каждом пересмотре хвостовая
масса включается в крайние ячейки, а отклонение общей массы распределения от 1
больше `1e-10` делает оценку недоступной.

Две альтернативы содержат Call K=100 и Put K=102 с весами 20/20 и 40/20.
Форвард 100, начальный фьючерсный остаток −2, полоса 0,55, IV 20%, RV 30%,
тенор один год, шаг пересмотра 60 с, издержки 0,10 за лот. В таблице максимум
числа ячеек по цене и медиана 11 замеров в Release после одного прогрева.

| Пересмотры | Ячейки до | Ячейки после | Время до, мс | Время после, мс |
| ---: | ---: | ---: | ---: | ---: |
| 60 | 961 | 219 | 8,79 | 15,43 |
| 240 | 3841 | 435 | 143,21 | 125,35 |

При четырёхкратном росте числа пересмотров ширина выросла в 1,99 раза.
На коротком замере точное разделение вероятности по порогам увеличило время.
[Замер до](../dump/portfolio-entry-review/grid-before.tsv) ·
[Замер после](../dump/portfolio-entry-review/grid-after.tsv)

Команда — `cmake-build-run/hedge_forecast_bench --portfolio-grid`.

### 3. Гамма и тета опционного PnL

Сценарий `effective` в `TestEntryWithOnlySmileIv` использует замороженные
коэффициенты улыбки, при которых стандартная и эффективная гаммы различаются.
До исправления опционный вклад Put был 11,6445 вместо 18,2125 в обоих режимах
прогноза затрат. После исправления при включённом и выключенном прогнозе
опционный вклад совпал с ручным расчётом по стандартным гамме и тете одной IV
с допуском `1e-8`. При включённом прогнозе стоимость открытия и снятия хеджа
совпала с расчётом по эффективной дельте. Живая фьючерсная IOC в обоих режимах
использовала эффективную дельту. [Лог до](../dump/portfolio-entry-review/strategy-before.log) ·
[Лог после](../dump/portfolio-entry-review/strategy-after.log)

Команда — `ctest --test-dir cmake-build-run -R '^vol_misprice$' --output-on-failure`.

### 4. Добровольный выход при невалидной улыбке

В `TestPortfolioExitOnInvalidSmile` до исправления заблокированный сигнал
`iv_gap` или `hold_vs_close` приводил к продаже после восстановления улыбки,
хотя сигнал уже исчез. После исправления на обоих тиках портфель удерживается.
Сохранившийся сигнал запускает продажу на валидной улыбке. Абсолютный дедлайн
фиксирует намерение закрыться на невалидной улыбке. Сделка выполняется после
восстановления улыбки в оставшемся торговом окне.
[Лог до](../dump/portfolio-entry-review/strategy-before.log)

Команда — `ctest --test-dir cmake-build-run -R '^vol_misprice$' --output-on-failure`.

### 5. Замена при временно недоступной оценке

В двух сценариях `feed_exit` продажа A (IOC №5) исполняется, фьючерсный хедж
корректируется, а оценка удерживаемой C затем блокируется устаревшим bid.
До исправления в этот момент терялся `replacement_ns`. После восстановления
котировки покупка выгодного B записывалась как обычный добор. При ухудшении
ask B стратегия повторно покупала A.

После исправления на тике без оценки C нет новой опционной заявки. При
восстановлении цены C покупка B (IOC №7) связана с исходной продажей A.
При выросшем ask B журнал содержит `replacement_no_buy` с тем же
`replacement_ns`. Подписанные суммы Fill совпали со сводками. В первом
сценарии остаток состоит из 1 C, 1 B и +4 фьючерсов, во втором — из 1 C и
−5 фьючерсов. [Лог до](../dump/portfolio-entry-review/feed-before.log) ·
[Лог после](../dump/portfolio-entry-review/feed-after.log) ·
[Сверка остатков](../dump/portfolio-entry-review/replacement-inventory.json)

Команда — `ctest --test-dir cmake-build-run -R '^feed_exit$' --output-on-failure`.

### Полный CTest

Прошли 29 из 29 тестов, включая `compare_hedge_replay`.
[Полный вывод](../dump/portfolio-entry-review/ctest.log)

### Повтор матрицы XEUR с лимитом 100

У каждого запуска сверены эффективные параметры с первым прогоном. Различия
ограничиваются путями сокета, дампа и чекпоинта. Остатки повторно сверены
по подписанным суммам Fill. PnL и издержки приведены в QUOTE.

| Режим | До 100, с | Ноги на цели | Позиция фьючерса на End | Оборот фьючерса | Издержки хеджа | Реализованный PnL | PnL по mid | PnL закрытия | Тики | Прогон, с |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| [staged-off](../dump/portfolio-entry-review/replay/staged-off/dump/staged-off/1/summary.txt) | 2726.5 | 100 P 1,1650 | +43 | 615 | 0.05215 | 0.593965 | -0.23985 | — | 3048875 | 507.3 |
| [staged-analytical](../dump/portfolio-entry-review/replay/staged-analytical/dump/staged-analytical/1/summary.txt) | 93.5 | 100 C 1,1675 | -53 | 671 | 0.05285 | 0.117548 | -0.08135 | — | 3048875 | 506.6 |
| [staged-fast_monte_carlo](../dump/portfolio-entry-review/replay/staged-fast_monte_carlo/dump/staged-fast_monte_carlo/1/summary.txt) | 93.5 | 100 C 1,1675 | -53 | 671 | 0.05285 | 0.117548 | -0.08135 | — | 3048875 | 508.8 |
| [staged-monte_carlo](../dump/portfolio-entry-review/replay/staged-monte_carlo/dump/staged-monte_carlo/1/summary.txt) | 93.5 | 100 C 1,1675 | -53 | 671 | 0.05285 | 0.117548 | -0.08135 | — | 3048875 | 500.2 |
| [portfolio-off](../dump/portfolio-entry-review/replay/portfolio-off/dump/portfolio-off/1/summary.txt) | 177.0 | 60 C 1,1650; 40 P 1,1650 | -17 | 613 | 0.05195 | 0.22573 | -0.08695 | — | 3048875 | 508.1 |
| [portfolio-analytical](../dump/portfolio-entry-review/replay/portfolio-analytical/dump/portfolio-analytical/1/summary.txt) | 67.0 | 20 C 1,1650; 40 C 1,1675; 40 P 1,1650 | -15 | 637 | 0.05135 | 0.256261 | -0.12085 | — | 3048875 | 510.7 |
| [portfolio-fast_monte_carlo](../dump/portfolio-entry-review/replay/portfolio-fast_monte_carlo/dump/portfolio-fast_monte_carlo/1/summary.txt) | 67.0 | 20 C 1,1650; 40 C 1,1675; 40 P 1,1650 | -15 | 637 | 0.05135 | 0.256261 | -0.12085 | — | 3048875 | 521.7 |
| [portfolio-monte_carlo](../dump/portfolio-entry-review/replay/portfolio-monte_carlo/dump/portfolio-monte_carlo/1/summary.txt) | 67.0 | 20 C 1,1650; 40 C 1,1675; 40 P 1,1650 | -15 | 637 | 0.05135 | 0.256261 | -0.12085 | — | 3048875 | 511.3 |

Во всех восьми сценариях последовательности IOC и Fill и итоговые PnL совпали
с первым прогоном. Разница в оценках из регрессионных тестов не изменила сделки
на этой ленте. Все фьючерсные Fill содержали `decision_mid`. Оценка полной
ликвидации снова недоступна из-за глубины последних стаканов.
[Сверка по каждому прогону](../dump/portfolio-entry-review/replay/comparison.json)

### Повтор сравнения политик с лимитом 20

Сравнение сохраняет горизонт 3600 с, аналитический прогноз, множители 100 000,
валюту USD и комиссии 0,30 USD. Параметры сверены с первым прогоном. Столбцы
с `до → после` используют журналы исполнений и итоговые сводки каждого запуска.

| Интервал | Политика | PnL закрытия, USD до → после | Реализованный PnL | PnL по mid | Подтверждённые замены до → после | Продажи без второй ноги | Оборот опц. / фьюч. | Остаток | Тики | Прогон, с |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: | ---: |
| 09.03–08.04 | [full-episode](../dump/portfolio-entry-review/replay/full-episode/dump/full-episode/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 3048875 | 521.1 |
| 09.03–08.04 | [full-rebalance](../dump/portfolio-entry-review/replay/full-rebalance/dump/full-rebalance/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 3048875 | 520.0 |
| 09.03–08.04 | [full-rebalance-no-replacement](../dump/portfolio-entry-review/replay/full-rebalance-no-replacement/dump/full-rebalance-no-replacement/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 3048875 | 520.3 |
| 09.03–31.03 | [march-episode](../dump/portfolio-entry-review/replay/march-episode/dump/march-episode/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 2454900 | 435.2 |
| 09.03–31.03 | [march-rebalance](../dump/portfolio-entry-review/replay/march-rebalance/dump/march-rebalance/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 2454900 | 443.2 |
| 09.03–31.03 | [march-rebalance-no-replacement](../dump/portfolio-entry-review/replay/march-rebalance-no-replacement/dump/march-rebalance-no-replacement/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 2454900 | 427.5 |
| 01.04–08.04 | [april-episode](../dump/portfolio-entry-review/replay/april-episode/dump/april-episode/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 593975 | 118.8 |
| 01.04–08.04 | [april-rebalance](../dump/portfolio-entry-review/replay/april-rebalance/dump/april-rebalance/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 593975 | 132.8 |
| 01.04–08.04 | [april-rebalance-no-replacement](../dump/portfolio-entry-review/replay/april-rebalance-no-replacement/dump/april-rebalance-no-replacement/1/summary.txt) | 0 → 0 | 0 | 0 | 0 → 0 | 0 | 0 / 0 | пусто | 593975 | 139.3 |

На полной поставке и обоих срезах снова 0 исполнений и 0 завершённых замен.
`rebalance` с включённой заменой и с выключенной заменой дал одинаковый
итоговый `hypothetical_close_pnl = 0 USD`. Экономический эффект замен на этой
выборке оценить нельзя.

Команды повтора из корня `trading-engine`. Скрипт сам запускает два C++ процесса
и проверяет фактические остатки.

```bash
out="$PWD/dump/portfolio-entry-review/replay"
python3 -B scripts/run_portfolio_entry_replay.py --suite matrix --output "$out" --listen cmake-build-run/listen --parallel 8
python3 -B scripts/run_portfolio_entry_replay.py --suite policies --output "$out" --listen cmake-build-run/listen --parallel 3
python3 -B scripts/run_portfolio_entry_replay.py --suite holdout --output "$out" --listen cmake-build-run/listen --parallel 6
```

Конфиги, логи и сводки лежат в [каталоге повтора](../dump/portfolio-entry-review/replay).
Повтор использует ту же поставку XEUR за 9 марта — 8 апреля 2026 г. Мартовский
и апрельский срезы не пересекаются между собой. Для периода за пределами
полной поставки нужны дополнительные данные.

## Исправления по повторному ревью

Регрессионные сценарии прогнаны на коде до и после исправлений. Протокол
использует те же сообщения venue. В таблицах время отсчитывается от первой
покупки опциона A (`EUCO_20260615_C_100`). Порядок, цены, заявки и ответы
сохранены по ID. Подписанные суммы Fill сверены с остатками сводки до и
после в каждом из трёх сценариев. [Сводка событий и остатков](../dump/portfolio-entry-second-review/order-audit.json)

### 1. Продажа подтверждённого остатка

`portfolio-reserved-sale` и `portfolio-partial-sale` подают тики с шагом 10 мс
при задержке исполнения 100 мс. До исправления на +110 мс отправлялась
лишняя sell IOC №3 на 2 A. В этот момент были подтверждены 2 A, sell IOC №2
резервировала оба контракта, а у buy IOC №1 оставался объём 3. Тесты
останавливали старый прогон на лишней заявке. После исправления
`sell leaves` вычитаются из подтверждённого остатка отдельно по каждой ноге.
Остаток активной покупки становится доступен к продаже после Fill.
[Лог до](../dump/portfolio-entry-second-review/feed-before.log)

| Сценарий | Время, мс | Заявки и ответы venue |
| --- | ---: | --- |
| Полная продажа | 0 | Buy №1 на 5 A |
| | 100 | Fill №1 на 2 A, leaves 3. Sell №2 на 2 A |
| | 110 | Заявок 0 |
| | 200 | Cancel №1 на оставшиеся 3 A. Fill №2 на 2 A, leaves 0 |
| Частичная продажа | 0 | Buy №1 на 5 A |
| | 100 | Fill №1 на 2 A, leaves 3. Sell №2 на 2 A |
| | 110 | Заявок 0 |
| | 200 | Fill №2 на 1 A, leaves 1. Заявок 0 |
| | 210 | Заявок 0 |
| | 220 | Cancel №2 на оставшийся 1 A. Sell №3 на освободившийся 1 A |
| | 320 | Fill №3 на 1 A, leaves 0. Cancel №1 на оставшиеся 3 A |

Конечный остаток в обоих сценариях — **0 A**, фьючерсный остаток — **0**.
[Полная продажа](../dump/portfolio-entry-second-review/after/portfolio-reserved-sale/1/summary.txt) ·
[Частичная продажа](../dump/portfolio-entry-second-review/after/portfolio-partial-sale/1/summary.txt)

### 2. Фьючерс эпизода при обновлении цепочки

`portfolio-pinned-future` вводит котировку `FCEU_20260616` через обычное
обновление книги, когда хедж уже открыт в `FCEU_20260617`. До исправления
заявка №4 покупала `FCEU_20260616` по 101. Сводка содержала +1 по нему
и −1 по `FCEU_20260617`. После исправления книга, оценка и заявки используют
инструмент, выбранный при отправке открывающей IOC. Привязка сохраняется
до обнуления фактических позиций и завершения всех IOC. Тест проверяет,
что после освобождения привязки цепочка опять выбирает ближайший фьючерс.
[Сводка до](../dump/portfolio-entry-second-review/before/portfolio-pinned-future/1/summary.txt)

| Время, мс | Заявки и ответы venue |
| ---: | --- |
| 0 | Buy №1 на 1 A |
| 100 | Fill №1 на 1 A. Sell №2 на 1 `FCEU_20260617` |
| 200 | Fill №2 на 1 `FCEU_20260617`. Появилась книга `FCEU_20260616`. Заявок 0 |
| 2100 | Sell №3 на 1 A |
| 2200 | Fill №3 на 1 A. Buy №4 на 1 `FCEU_20260617` по 100,40 |
| 2300 | Fill №4 на 1 `FCEU_20260617` |

Подписанные суммы Fill на `End` — **0 A**, **0 `FCEU_20260617`**, **0 `FCEU_20260616`**.
По `FCEU_20260616` отправлено 0 заявок. [Сводка после](../dump/portfolio-entry-second-review/after/portfolio-pinned-future/1/summary.txt)

Команда для обоих P1. Аргумент сохраняет журналы вместо удаления временного каталога.

```bash
out=dump/portfolio-entry-second-review/reproduce
mkdir -p "$out"
cmake-build-run/feed_exit_test "$out"
```

### 3. Статистика Monte Carlo при детерминированной стоимости

`PortfolioDeterministicMonteCarlo` использует двухногий портфель, горизонт 59 с,
шаг пересмотра 60 с и начальный остаток +1 фьючерс. При суммарной опционной
дельте +2,2 начальная продажа 3 лотов стоит 6, а закрывающая покупка 2 лотов
стоит 4. До исправления `total()` был 10, а `stddev`, `p50`, `p90` и `p95`
содержали `NaN`. После исправления `total() = 10`, `stddev = 0`,
`p50 = p90 = p95 = 10`. [Лог теста до](../dump/portfolio-entry-second-review/forecast-before.log)

Команда — `ctest --test-dir cmake-build-run -R '^hedge_forecast$' --output-on-failure`.

### Полная сборка и CTest

Release, 29 из 29 тестов прошли. [Лог CTest](../dump/portfolio-entry-second-review/ctest.log)

```bash
cmake --build cmake-build-run -j 8
ctest --test-dir cmake-build-run --output-on-failure -j 8
```
