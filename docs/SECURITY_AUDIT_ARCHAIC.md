# xollvm-ndk — Índice da auditoria (branch `Archaic`)

Ponto de entrada único para tudo que foi produzido nesta auditoria. Os
detalhes técnicos completos de cada rodada ficam nas próprias mensagens de
commit (fonte da verdade) — aqui é só um mapa para achar as coisas.

## Onde está tudo

- **Commits, em ordem:**
  | Commit | Rodada | Resumo |
  |---|---|---|
  | `37461cd` | 1 | Bugs de crash/miscompilação + 1 falha criptográfica crítica + hardening de CI. Detalhe completo: `SECURITY_AUDIT_ARCHAIC_ROUND1.md` neste mesmo diretório. |
  | `e79f0b0` | 2 | Bug crítico de hoisting de alloca + 8 outros bugs de crash/correção/determinismo. |
  | `3f4a556` | 3a | Parsing de flags endurecido (incl. 1 bug que permitia burlar validação com valor negativo) + 2 bugs de ordenação do pipeline. |
  | `6b724cc` | 3b | 3 parsers numéricos remanescentes endurecidos contra entrada malformada. |
  | `5759fa8` | 4 | Bug mais severo de toda a auditoria (índice sem limite no handler de CALL da VM) + 5 outros bugs; cobertura de implementação fechada em 100% dos passes. |

  `git log --oneline` (antes do merge, na branch `fix/security-audit-archaic`)
  mostra os 5 na ordem certa; `git show <hash>` traz a mensagem completa com
  a lista bug-a-bug.

- O histórico de revisão (PR #14) tem um comentário-resumo por rodada (2ª,
  3ª e 4ª — a 1ª foi a descrição de abertura do PR).
- **`SECURITY_AUDIT_ARCHAIC_ROUND1.md`** (neste diretório) — relatório
  detalhado da 1ª rodada, incluindo os itens documentados-mas-não-corrigidos
  e a lista do que foi checado e já estava correto.
- **`FLAG_GRADES.md`** (neste diretório) — nota 1–10 por flag/pass,
  atualizada após a 4ª rodada, com justificativa curta de cada nota.

## Limitação que vale repetir

Nenhuma correção foi compilada: não havia toolchain LLVM 21.1.8 disponível
no ambiente usado para a auditoria. Toda verificação foi por leitura
cuidadosa do código ao redor, diff de balanceamento de chaves/parênteses
contra a versão anterior de cada arquivo, e scripts numéricos (Python) para
a matemática de criptografia/parsing. Rode o CI do projeto para confirmar.

## O que ficou de fora

Esta auditoria cobriu correção, segurança de memória, determinismo e
hardening de CI/supply-chain. Ela não foi além disso para a camada de
anti-análise/anti-detecção do projeto (VM, anti-decompilador, predicados
opacos) — uma 5ª rodada chegou a ser lançada nessa direção e foi
interrompida antes de qualquer correção ser aplicada; nada dela está
commitado.
