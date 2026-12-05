# Trading engine

Прогон датасета — два процесса, в этом порядке: venue из `backtest-engine`, затем `listen` из этого репозитория. Датасет открывает venue по путям, которые `listen` передаёт в `Open`.

Перед запуском, сменой конфига фида или новым путём стратегии прочитай [`docs/CONTEXT.md`](docs/CONTEXT.md).

Пиши сообщения коммитов в формате Conventional Commits: `тип(область): краткое описание`. Область необязательна. Выбирай тип по сути изменения: `feat`, `fix`, `refactor`, `chore`, `docs`, `test` и т. д. Примеры: `feat: add portfolio liquidation`, `refactor(hedging): simplify delta updates`.
