	.macro align64
		.if VER_64BIT == 1
			.p2align 3
		.else
			.p2align 2
		.endif
	.endm

	.macro space64 x:req
		.if VER_64BIT == 1
			.space \x
		.endif
	.endm

	.macro ptrvalue x:vararg
		.if VER_64BIT == 1
			.quad \x
		.else
			.int \x
		.endif
	.endm
