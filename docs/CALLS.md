# Arquitetura dos passes de chamadas — Archaic

Este documento separa transformações de chamadas de recursos que apenas parecem semelhantes. A regra do Archaic é manter a configuração local por função sempre que a transformação puder ser decidida sem estado compartilhado; estruturas realmente compartilhadas ficam no nível do módulo.

## Passes existentes e adicionados

| Pass | Escopo de configuração | Transformação | Custo / observação |
|---|---|---|---|
| `fw` | Por função e por call site | Cria uma cadeia de wrappers privados entre o chamador e o destino. | Cada camada é uma chamada real; aumenta tamanho e latência. |
| `icall` | Resolver/cache por função; tabela legada por função ou módulo; dual-share por função | Converte chamadas diretas elegíveis em chamadas indiretas via resolver runtime, tabela codificada ou duas shares XOR independentes. | Cache atômico só no resolver; imports externos permanecem visíveis. |

**Escolha entre modos:** `mode=resolver` mantém o despacho em um resolver privado por função; com `cache=1`, a resolução é guardada após o primeiro uso, mas cada call site ainda chama o resolver e faz um load atômico. `mode=table` decodifica o ponteiro em uma tabela e executa um load volátil por chamada. `mode=dual` divide cada offset relativo em duas shares XOR, mantidas em globals privadas separadas e reconstruídas no call site com dois loads voláteis; nesta versão, exige `scope=function`. A técnica aumenta os loads e o armazenamento em relação a `table`; ela dificulta a leitura estática direta da tabela, mas não é criptografia nem impede reconstrução dinâmica. Nenhum modo remove a referência ao símbolo de destino do binário. O `callTrampoline` do `adec` é uma alternativa menor, baseada em slot volátil na stack, mas não oferece uma proteção superior comprovada ao `icall`; não foi criado um terceiro pass redundante.
| `vcall` | Seleção por função; tabelas podem ser compartilhadas em modo experimental | Usa despacho por tabela virtual, variação de índice e entradas decoy. | Mais pesado que `icall`; testar especialmente com LTO e ABI C++. |
| `indbr` | Por função; tabela pode ser por função ou módulo | Converte branches elegíveis em `indirectbr`. | Altera o CFG; não é um indirect call. |
| `indgv` | Por função; tabela pode ser por função ou módulo | Indireciona referências elegíveis a globais. | Não altera a chamada de função; TLS e usos especiais permanecem diretos. |
| `adec(callTrampoline)` | Por função, dentro do orçamento do ADec | Converte `CallInst` elegíveis em chamadas via slot volátil local. | Técnica interna do ADec; não cobre `invoke`. |
| `fpart` | Por função | Extrai uma região de loop para uma função auxiliar. | Muda fronteiras de função e ABI local; rejeita regiões não suportadas. |
| `fmerge` | Global por módulo | Mescla funções elegíveis em super-funções. | É uma transformação de módulo e deve rodar antes dos passes por função. |

O Archaic também possui a técnica `callTrampoline` dentro de `adec`. Ela é selecionada por `adec(callObfuscation=1)` ou por `-adec-techniques=callTrampoline`; usa um slot volátil local e converte apenas chamadas `CallInst` elegíveis. Não é um pass independente e não cobre `invoke`.

## Como escolher

- **Só uma camada de encaminhamento:** `fw(prob=25,depth=1)`.
- **Indireção por tabela:** `icall(prob=60,scope=function)`.
- **Despacho virtual mais elaborado:** `vcall(prob=25,indexStrength=2,addDecoyEntries=1)`.
- **Combinação moderada:** `fw(prob=15,depth=1),icall(prob=40,scope=function)`. Os passes atuam em etapas diferentes; o wrapper gerado não é reprocessado recursivamente.
- **Proteção de CFG:** combine `indbr` ou `flattening` conforme as regras de compatibilidade documentadas. Não trate `indbr` como substituto de `icall`.

## Política de escopo

1. `-obf-default` define um perfil padrão para as funções elegíveis da unidade de compilação.
2. Uma anotação `obf:` na função pode ativar ou sobrescrever parâmetros daquele pass somente naquela função.
3. `fw`, `fpart`, `icall`, `vcall`, `indbr` e `indgv` executam como passes de função. A seleção, orçamento e estruturas locais são independentes por função.
4. `scope=module` é uma opção explícita apenas nos passes que oferecem tabela compartilhada. Não transforma a configuração inteira em uma única configuração global.
5. `strenc`, `aes_stub` e `fmerge` são passes de módulo.

## Técnicas externas pesquisadas

O Hikari documenta `fw` (FunctionWrapper), que insere funções intermediárias nos call sites. O Archaic agora tem uma implementação moderna por função, com limites de ABI e parâmetros próprios. Referência: [Hikari FunctionWrapper.cpp](https://github.com/HikariObfuscator/Core/blob/master/FunctionWrapper.cpp).

O Hikari também possui `fco` (FunctionCallObfuscate), que substitui referências a funções por resolução via `dlopen`/`dlsym` e configuração externa de nomes. **O Archaic não implementa essa forma de mascaramento de imports.** Ela altera a resolução de dependências em runtime, pode falhar por visibilidade de símbolos e namespaces do linker Android, e dificulta auditoria de dependências. O Archaic mantém chamadas externas e imports explícitos; `fw(external=include)` apenas acrescenta uma camada de forwarding, não esconde o símbolo importado. Referência: [Hikari FunctionCallObfuscate](https://github.com/HikariObfuscator/Hikari/wiki/FunctionCallObfuscate).

O Polaris documenta `indcall` e `indbr`; no Archaic, as funções equivalentes já existem como `icall` e `indbr`, com regras próprias para PIC, EH e inicialização. Referência: [Polaris-Obfuscator](https://github.com/obf-compiler/Polaris-Obfuscator-2).

## Validação necessária

A presença do pass e dos padrões no LLVM IR não prova que todos os alvos Android funcionam. Antes de habilitar em produção, validar pelo menos:

- LLVM 21.1.8 / NDK r30, AArch64 Android.
- Chamadas C e C++, retorno de ponteiros, structs, `sret`, `byval`, `signext` e `zeroext`.
- `invoke` com exceções C++ e unwind.
- funções externas com `external=skip` e `external=include`.
- `-O0`, `-O2`, LTO e builds PIC de shared libraries.
- tamanho do ELF, relocations, latência e comportamento multithread.

Não execute CI automaticamente nesta etapa. A validação deve ser iniciada deliberadamente quando o código e o ambiente local estiverem prontos.
