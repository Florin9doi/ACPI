/* Empty base relocation block: the code is position independent, but UEFI
   loaders expect a .reloc section in a relocatable image. */
    .section .reloc, "a"
    .long 0, 10
    .word 0
    .section .note.GNU-stack, "", @progbits
