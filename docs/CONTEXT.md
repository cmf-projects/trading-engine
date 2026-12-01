# Trading engine — контекст агента

Ориентация по этому репозиторию. Семантика фильтров и книги — [`VOL_FILTER_FLOW.md`](VOL_FILTER_FLOW.md). Что обучение не двигает — [`NOT_TRAINED.md`](NOT_TRAINED.md). Протокол кадров — соседний `wire-engine`.

## Роли

**Venue** — репозиторий `backtest-engine`, бинарь `build/population_venue`. Слушает Unix-сокет, владеет файлами поставки, матчингом и часами `pop_ts`. Свой конфиг (`options/population_venue.toml`) задаёт только сокет и таймаут дренажа. Пути к данным приходят в `Open` от движка.

**Trading engine** — этот репозиторий, бинарь `build/listen`. Один процесс: соединяется с venue, создаёт очереди популяции, открывает ленту, на каждом тике считает стратегию и шлёт `Advance`.

**Стратегия** живёт внутри `listen`. На прогоне это `VolMisprice`: один фьючерс и один опцион, IOC в лучшую цену.

Прогон закончен, когда venue уже слушает сокет, `listen` завершился с кодом 0, в логе есть `ticks=`, и в `dump/<population_id>/<slot_id>/` лежит `summary.txt`.

## Запуск

Оба процесса обязательны. Сначала venue, потом `listen`. Сокет в обоих конфигах один и тот же, по умолчанию `/tmp/cmf-population.sock`. Если прошлый venue умер и сокет остался, его удаляют до нового старта.

Из `backtest-engine`:

```bash
make build
rm -f /tmp/cmf-population.sock
make population
```

`make population` держит процесс. Датасет он ещё не читает.

Из корня `trading-engine`, когда в логе venue есть ожидание движка:

```bash
cmake -S . -B build && cmake --build build --target listen -j
CONFIG=options/engine-june.toml ./build/listen
```

`listen` аргументов не принимает. Файл конфига — переменная `CONFIG`. Без неё берётся `options/engine.toml`. Рабочий каталог — корень репозитория, чтобы `dump/` лежал рядом с исходниками.

Июньский цикл, на котором уже есть филы: `options/engine-june.toml`, данные `backtest-engine/data-xeur/june/{fut,opt}`, `population_id` `6f1c2a40-7b3e-4d1a-9c55-2e8a0b7d4f11`. Шаг часов venue в этом файле `step_ns = 100000000` (100 мс). `options/train-june.toml` для этого прогона не используется: там другой шаг и ключи, которые `listen` не применяет.

После прогона venue останавливают. Повтор с тем же `population_id` и слотом затирает `trades_<mode>.tsv` на первой пачке филов и переписывает `summary.txt`, `config.toml`, `model.toml` в конце.

## Что делает listen

`RunFeed` (`src/app/run.cc`):

1. Проверяет, что заданы `fut_dataset` и `opt_dataset`.
2. Открывает два компонента, `sec_code=*`, и один слот `slot_id=1`.
3. Складывает тики в книгу и цепочку экспирация → фьючерс → страйки.
4. `VolMisprice::OnTick`. После `rv_bars` минутных баров фьючерса `fair_vol` — реализованная волатильность. Если уровень Калмана выше `fair_vol` на `edge_in`, продаёт `qty` опционов; ниже — покупает; внутри `edge_out` закрывает. Дельту уже взятого опциона хеджирует фьючерсом, когда расхождение больше порога. Динамический порог пересчитывается на тике: `max(0.5, hedge_multiple * стоимость_круга_в_тиках * |позиция| * гамма * шаг цены)`.
5. Заявки — IOC в касание. Свои филы пишет дамп.
6. В конце дампа вызывает `SessionDump::Finish`.

Ключи `[strategy]`, которые `listen` читает и ставит на `VolMisprice`: `mode`, `edge_in`, `edge_out`, `qty`, `position_limit`, `hedge_band`, `hedge_cost_ticks`, `hedge_spread_mode`, `hedge_spread_window_days`, `hedge_multiple`, `rv_bars`, `q`, `[strategy.dump] dir` и `batch_trades`. Остальные ключи `[strategy]` в файле на этот прогон не действуют. `mode` попадает в имя файла сделок и в шапку, коэффициенты на тике не подбирает.

Ключ `[strategy].hedge_spread_mode` определяет порог хеджа и источник оценки стоимости круга во фьючерсе:

- `"current"` — текущий полный bid–ask спред фьючерса в тиках.
- `"median"` — медиана исторических спредов в том же часе UTC.
- `"p90"` — 90-й перцентиль той же выборки (метод ближайшего ранга).
- `"fixed"` — при положительном `hedge_band` порог равен этому значению в контрактах. При нуле порог динамический, стоимость круга берётся из `hedge_cost_ticks`. Это режим по умолчанию.

В режимах `current`, `median` и `p90` порог всегда динамический. Отступы в TOML визуально группируют параметры и оставляют их ключами секции `[strategy]`.

`hedge_spread_window_days` задаёт ширину окна для `median` и `p90` в календарных днях. Задаётся целым положительным числом, по умолчанию 7.

История берёт первый доступный двусторонний стакан каждой минуты по текущему фьючерсу. В оценку входят только предыдущие минуты. Пока выборка пуста, используется текущий спред. Для сравнения прогонов задавай разные `population_id` или `[strategy.dump].dir`.

`population_id` — строка `[A-Za-z0-9_-]+`. По ней называется папка дампа. Внутри — папка слота. Сейчас слот один, `1`. Несколько стратегий в популяции — несколько слотов и несколько таких папок.

## Дамп

`dump/<population_id>/<slot_id>/` (или `dir` из конфига):

| файл | содержимое |
|---|---|
| `trades_<mode>.tsv` | один файл на слот и режим. Шапка `mode`, `population`, `slot`, затем филы: инструмент, `right`, `strike`, `expiry`. Пачка дописывается каждые `batch_trades` (20), хвост — в конце |
| `summary.txt` | филы, cash, realized_pnl, pnl, open_positions, строки `open` |
| `config.toml` | конфиг прогона |
| `model.toml` | состояние `VolMisprice` на конец ленты: fair_vol, Калман, q, пороги. Контракт сделки здесь не пишется, он в файле филов |

`cash` — сумма `−sign × price × qty` по филам. `realized_pnl` — закрытые круги по средней цене. `pnl = cash + Σ(позиция × последний двусторонний mid)`. Mid — `(bid+ask)/2`; пустая сторона предыдущий mid не затирает. Нет mid у открытого остатка — строка `pnl -` и `note open_unmarked`.

Пока `open_positions > 0`, в сводке есть `note negative_pnl_only_after_sale`: отрицательное число в `pnl` — оценка остатка. Зафиксированным убыток становится после продажи (колл продан ниже средней, шорт фьючерса выкуплен выше). Строка `open` — инструмент, позиция, средняя, mid.

## Что уже собрано и чем это не является прогоном

Библиотека `src/strategy/` покрыта тестами `tests/*_test`. Сборка одного теста: `cmake --build build --target <имя>`. Эти модули `RunFeed` не вызывает. Результат по датасету — только пара venue + `listen`.

| модуль | что умеет |
|---|---|
| `black76` | цена и IV Black-76 |
| `filter` | локальный уровень Калмана по IV |
| `smile` | срез level / skew / curvature, без обучаемых весов |
| `realized_vol` | EWMA и HAR (`FitHar`) |
| `gamma_score`, `hedge_cost`, `break_even`, `dynamic_hedge`, `discrete_hedge` | стоимость хеджа и порог |
| `expected_pnl`, `strike_rank`, `portfolio`, `vol_risk` | ожидаемый PnL, отбор страйков, риск улыбки |
| `open_book` | книга gamma: Opening → Hedging → Active → Closing, разложение Тейлора, свой дамп `fill_dump` |
| `strategy_state` | режимы Train / Frozen / Adaptive, бинарный чекпоинт, обучение `process_var`, бет HAR и полураспада EWMA. Политика и улыбка не учатся — [`NOT_TRAINED.md`](NOT_TRAINED.md) |

[engine.example.toml](../options/engine.example.toml) описывает все ключи, которые загружает `listen`. Конфиги для прогонов — `options/engine.toml` и `options/engine-june.toml`. Настройки HAR, чекпоинта и обучения для `strategy_state` собраны в [strategy-state.example.toml](../options/strategy-state.example.toml).
