# Auditoria de compatibilidade com Hikari

Data da revisão: 2026-12-19  
Destino: branch `Archaic`  
Base: Hikari público/arquivado e branch `feature/icall-runtime-resolver`.

## Resultado executivo

O Archaic já cobre a maior parte das técnicas relevantes do Hikari para LLVM IR e C/C++: Function Wrapper, indireção de branches, criptografia de strings, BCF, split de blocos, substitution, flattening e anotações por função. Não é recomendável portar o Hikari antigo literalmente: o repositório original foi arquivado e o próprio mantenedor o descreve como projeto experimental/depreciado.

| Recurso do Hikari | Situação no Archaic | Decisão |
|---|---|---|
| FunctionWrapper (`fw`) | Implementado como pass por função/call site, com profundidade, probabilidade, limites e política de externos. | Mantido; adicionadas regressões explícitas para `external=skip` e composição com `icall`. |
| IndirectBranching | Implementado como `indbr`, com tabela PIC-safe inicializada em runtime. | Já coberto; não portar código legado. |
| StringEncryption | Implementado como `strenc`, com cifras e política configurável para strings de formato. | Já coberto; implementação atual é mais adequada ao LLVM 21. |
| Bogus Control Flow | Implementado como `bcf`, com parâmetros próprios e integração ao pipeline. | Já coberto; não substituir pelo código antigo do Hikari. |
| Split Basic Block | Implementado como `split`. | Já coberto. |
| Instruction Substitution | Implementado como `substitution`. | Já coberto. |
| Control-Flow Flattening | Implementado como `flattening`. | Já coberto. |
| Function annotations | Implementadas via `annotate("obf: ...")`, `-obf-default`, opt-out e configuração por função. | Já coberto e mais flexível. |
| AntiClassDump | Recurso voltado à metadata/runtime Objective-C e ao ecossistema class-dump. Não corresponde ao alvo atual Android NDK C/C++/ELF. | Não portar como pass genérico. Reavaliar somente se o projeto passar a compilar Objective-C com runtime compatível. |
| FunctionCallObfuscate (FCO) | O Hikari troca resolução de chamadas externas por `dlopen`/`dlsym` e configuração de nomes. | Não portar para mascarar imports. Pode alterar resolução/visibilidade de símbolos e comportamento do linker Android. `icall` e `fw` não escondem imports. |

## Auditoria da branch de teste

A branch disponível com perfil de teste é `feature/icall-runtime-resolver`; não existe uma branch chamada literalmente `test`. Ela divergiu de `Archaic`, portanto não foi feito merge integral nem cópia cega de arquivos.

A comparação identificou cobertura adicional de regressão que não estava na suíte Archaic:

- política explícita `fw(external=skip)`;
- política explícita `icall(external=skip)`;
- backend legado `icall(mode=table)`.

Esses três casos foram adicionados à suíte da branch Archaic. Os testes de wrapper por função, composição `fw + icall`, cache do resolver, modo sem cache, isolamento por função e escopo de tabela já estavam cobertos por casos existentes em Archaic; não foram duplicados.

### O que não foi portado da branch de teste

- Implementações antigas de `FunctionWrapper.cpp` e `IndirectCall.cpp`: Archaic já contém versões posteriores e documentação atualizada.
- Gates redundantes de `icall`: os casos atuais já verificam resolver/cache, política de externos e modo legado; foram adicionadas apenas as lacunas identificadas.
- Código de FCO com `dlopen`/`dlsym`: não atende à política de manter imports externos explícitos.

## Regressões adicionadas

- `rt_fw_external_skip`: garante que chamadas internas sejam envolvidas e `atoi` permaneça direto.
- `rt_icall_external_skip`: garante que chamadas internas usem o resolver e chamadas externas/variádicas permaneçam diretas.
- `rt_icall_table_legacy`: mantém cobertura do backend de tabela legado.

Os gates inspecionam LLVM IR. Eles não substituem build, testes de runtime em Android ARM64, validação de EH/LTO/PIC ou benchmark.

## Validação pendente

Nenhuma GitHub Action, CI ou build foi executada nesta auditoria. A compatibilidade efetiva com LLVM 21.1.8 / NDK r30 / AArch64 precisa ser confirmada em build local e testes de runtime.

## Referências

- Hikari: https://github.com/HikariObfuscator/Hikari
- Hikari FunctionWrapper: https://github.com/HikariObfuscator/Hikari/wiki/FunctionWrapper
- Hikari FunctionCallObfuscate: https://github.com/HikariObfuscator/Hikari/wiki/FunctionCallObfuscate
- Hikari Function Annotations: https://github.com/HikariObfuscator/Hikari/wiki/Functions-Annotations
