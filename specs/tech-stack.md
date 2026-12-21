# Устройство и проверка trading-engine

Срез ветки `dev` на `3b11f85`. Пути приведены от корня репозитория. Состав целей и зависимости определяет [CMakeLists.txt](../CMakeLists.txt).

## Сборка

C++23, CMake от 3.14, Threads, OpenMP от 4.0 для планировщика, pkg-config и json-c для чекпоинтов, Eigen 3.4 для линейной алгебры. Через FetchContent подключены `wire-engine` (по умолчанию ветка `dev`), spdlog, toml++ и при отсутствии локального Eigen сам Eigen. Для повторяемости стоит записывать фактическую ревизию `wire-engine`. Python 3.11+ включает тесты скриптов в CTest. Для сверки метрик браузера с Python в `estimator_report` нужен Node.js.

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Сборка только `listen` не собирает все тесты. Проверить список доступных тестов можно командой `ctest --test-dir build -N`.

## От входа к результату

| Подсистема | Основные файлы | Тесты CTest |
|---|---|---|
| Запуск и параметры | `cmd/listen/main.cc`, `src/config/{config,population,market_time,smile_settings}.cc` | `config`, `multi_feed` |
| Очереди, соединение и часы | `src/control/conn.cc`, `src/app/{open,run}.cc`, `src/parallel/worker_team.cc` | `control`, `bus`, `multi_feed`, `multi_market`, `feed_exit` |
| Книга и цепочка контрактов | `src/book/{book,chain}.cc` | `book`, `chain` |
| IV, улыбка, греки | `src/strategy/gamma_scalping/{black76,filter,smile,smile_validator,svi,smile_dynamics,dynamics_checkpoint}.cc` | `black76`, `vol_filter`, `smile`, `svi`, `smile_dynamics`, `effective_greeks` |
| Сигналы, портфель и стоимость хеджа | `src/strategy/gamma_scalping/{vol_misprice,portfolio_entry,realized_vol,expected_pnl,hedge_cost,hedge_forecast,dynamic_hedge,discrete_hedge}.cc` | `vol_misprice`, `realized_vol`, `expected_pnl`, `hedge_cost`, `hedge_forecast`, `dynamic_hedge`, `discrete_hedge` |
| IOC, исполнения и дамп | `src/consumer/orders.cc`, `src/app/session_dump.cc` | `orders`, `option_spread`, `feed_exit`, `multi_feed` |
| Эксперименты IV и RV | `src/app/estimator_feed.cc`, `src/estimator/`, `cmd/fit_rv/main.cc`, `scripts/{estimator_report,rv_report}.py` | `estimator_feed`, `estimator_journal`, `estimator_report`, `rv_fit`, `rv_report` |

`te_portfolio` с `open_book` и `strategy_state`, а также `te_vector_filter` имеют собственные тесты. Для определения поведения `listen` следует проследить вызовы из `RunFeed`. Наличие библиотеки в сборке само по себе не подтверждает её участие в торговом цикле.

## Запуск на поставке

1. Прочитать [описание запуска](../docs/CONTEXT.md), выбрать доступные партиции, общий сокет, отдельный `population_id` и подходящий чекпоинт. Повторный запуск в тот же слот заменяет файлы предыдущего результата.
2. В корне соседнего `backtest-engine` выполнить `make build`, затем `make population` и дождаться готовности venue.
3. Из корня `trading-engine` запустить `CONFIG=options/engine-june.toml ./build/listen` для соответствующей поставки. `listen` без `CONFIG` читает `options/engine.toml` и не принимает аргументы. Пути из `Open` разрешает venue относительно своего каталога.
4. Проверить код выхода, положительное `ticks=`, `summary.txt` каждого слота и для нескольких вариантов `strategies.tsv`. При анализе PnL отдельно проверить остатки и незавершённые заявки. Остановить venue после прогона.

[Пример нескольких вариантов](../options/engine-multi.example.toml) · [Пример IV](../options/estimator.example.toml) · [Пример RV](../options/estimator-rv.example.toml) · [Журналы и отчёты](../docs/ESTIMATOR_EVALUATION.md)
