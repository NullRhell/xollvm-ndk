# Arquitetura dos passes de chamadas — Archaic

Este documento diferencia transformação de chamadas, alteração do CFG e
indirecionamento de dados. Os três passes indiretos são independentes e não
compartilham tabelas ou decodificadores.

## Passes

| Pass | Escopo | Transformação | Custo / observação |
|---|---|---|---|
| `fw` | Por função e callsite | Cria wrappers privados entre chamador e destino. | Cada camada é uma chamada real; aumenta tamanho e latência. |
| `icall` | Por callsite | Converte chamadas diretas elegíveis com duas camadas relativas privadas: API Call Indirection + target encoding. | Loads voláteis e três células escalares por chamada (dois endereços e uma chave); só destinos locais/hidden/protected em ponteiros integrais de 64 bits; ignora loops por padrão. |
| `vcall` | Seleção por função | Usa despacho virtual, variação de índice e entradas decoy. | Mais pesado que `icall`; testar com LTO e ABI C++. |
| `indbr` | Por função | Converte branches elegíveis em `indirectbr` com máscara derivada da célula em stack slots locais. | Altera o CFG; ignora loops por padrão, invalida análises de CFG e requer ponteiros integrais de 64 bits. |
| `indgv` | Por função | Redireciona referências elegíveis a globais por um resolver privado por função. | Uma chamada ao resolver por referência reescrita; TLS e usos especiais permanecem diretos. |
| `adec(callTrampoline)` | Por função, dentro do orçamento ADec | Converte `CallInst` elegíveis em chamadas via slot volátil local. | Técnica interna do ADec; não cobre `invoke`. |
| `fpart` | Por função | Extrai uma região de loop para função auxiliar. | Muda fronteiras de função e ABI local; rejeita regiões não suportadas. |
| `fmerge` | Global por módulo | Mescla funções elegíveis em super-funções. | Transformação de módulo; deve rodar antes dos passes por função. |

## Arquitetura dos três passes indiretos

- **`icall`:** cada callsite tem três células escalares privadas (dois endereços e uma chave). A camada
  externa (API Call Indirection) decodifica o endereço da célula interna; a
  camada interna decodifica o destino da chamada. Cada camada usa chave,
  relocation relativa e load volátil independentes. Não há
  `EncryptedPtrTable`, pool compartilhado, resolver runtime, construtor ou guard.
  Imports/preemptible continuam diretos; isto não remove o símbolo do dynsym/PLT.
- **`indbr`:** cada destino de branch é codificado por XOR em uma célula
  `alloca` da função, usando store/load volátil e máscara derivada do endereço
  da célula. EH/funclets, blocos inalcançáveis e destinos `unreachable` são
  ignorados; arestas críticas são divididas quando possível.
- **`indgv`:** cria um resolver privado por função, com despacho `switch`
  por IDs dispersos por função, para devolver o endereço de cada global
  selecionada. ConstantExpr aninhadas e agregados suportados são materializados;
  aliases, EH e opcodes não suportados permanecem diretos. Não compartilha estado.

Os três passes não usam `EncryptedPtrTable`. `indbr` e `indgv` rejeitam
`scope=module`; `icall` é sempre por callsite e os parâmetros legados
`mode`, `cache` e `scope` não selecionam implementações alternativas.

## Como escolher

- **Encaminhamento:** `fw(prob=25,depth=1)`.
- **Chamadas indiretas:** `icall(prob=60)`.
- **Despacho virtual:** `vcall(prob=25,indexStrength=2,addDecoyEntries=1)`.
- **Combinação moderada:** `fw(prob=15,depth=1),icall(prob=40)`. O wrapper
  gerado não é reprocessado recursivamente.
- **Proteção de CFG:** combine `indbr` ou `flattening` conforme as regras de
  compatibilidade. `indbr` não substitui `icall`.

## Política de escopo

1. `-obf-default` define um perfil padrão para funções elegíveis da unidade.
2. Uma anotação `obf:` pode ativar ou sobrescrever parâmetros de um pass
   somente naquela função.
3. `fw`, `fpart`, `icall`, `vcall`, `indbr` e `indgv` são passes de
   função; seleção, orçamento e estruturas locais são independentes por função.
4. `scope=module` é rejeitado por `indbr` e `indgv`. `icall` ignora o
   escopo legado e mantém células independentes por callsite. `loops=skip` é
   o padrão para `indbr` e `icall`; `loops=include` permite os candidatos em loops.
5. `strenc`, `aes_stub` e `fmerge` são passes de módulo.

## Técnicas externas pesquisadas

O Hikari documenta `fw` (FunctionWrapper), que insere funções intermediárias
nos callsites. O Archaic tem implementação por função com limites de ABI e
parâmetros próprios. Referência: [Hikari FunctionWrapper.cpp](https://github.com/HikariObfuscator/Core/blob/master/FunctionWrapper.cpp).

O Hikari também possui `fco` (FunctionCallObfuscate), que substitui referências
a funções por resolução via `dlopen`/`dlsym` e configuração externa de nomes.
**O Archaic não implementa essa forma de mascaramento de imports.** Ela altera
a resolução de dependências em runtime e pode falhar por visibilidade de
símbolos e namespaces do linker Android. O Archaic mantém chamadas externas e
imports explícitos. Referência: [Hikari FunctionCallObfuscate](https://github.com/HikariObfuscator/Hikari/wiki/FunctionCallObfuscate).

O Polaris documenta `indcall` e `indbr`; no Archaic, as funções equivalentes
são `icall` e `indbr`, com regras próprias para PIC e EH.
Referência: [Polaris-Obfuscator](https://github.com/obf-compiler/Polaris-Obfuscator-2).

## Validação necessária

A presença do pass e dos padrões no LLVM IR não prova que todos os alvos Android
funcionam. Validar no mínimo:

- LLVM 21.1.8 / NDK r30, AArch64 Android.
- Chamadas C/C++, retorno de ponteiros, structs, `sret`, `byval`,
  `signext` e `zeroext`.
- `invoke` com exceções C++ e unwind.
- Imports externos e símbolos ELF default-visible, hidden e protected.
- `-O0`, `-O2`, LTO e builds PIC de shared libraries.
- Tamanho do ELF, relocations, latência e comportamento multithread.

A build de teste e os smoke tests automatizados não substituem os testes de
runtime no dispositivo Android.
