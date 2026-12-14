# tinyscript-runtime.wasm's exception tag, which a --target wasm module imports as
# tinyscript.exception: a guest throw and the runtime's thrown errors carry a value's bits in it, and
# the module's try_table catches both. C cannot name a tag or throw, so both are written here.

	.tagtype exception i64
	.globl exception
exception:

	.globaltype __stack_pointer, i32

# ta_wasm_throw(bits, stack): throws the tag with bits; it does not return. The throw leaves every C
# frame of the runtime above the engine's catch without running their epilogues, so the C stack
# pointer is set first to where it was when the engine called in (stack).
	.globl ta_wasm_throw
	.type ta_wasm_throw,@function
ta_wasm_throw:
	.functype ta_wasm_throw (i64, i32) -> ()
	local.get 1
	global.set __stack_pointer
	local.get 0
	throw exception
	unreachable
	end_function

# ta_wasm_stack_pointer(): the C stack pointer at the call.
	.globl ta_wasm_stack_pointer
	.type ta_wasm_stack_pointer,@function
ta_wasm_stack_pointer:
	.functype ta_wasm_stack_pointer () -> (i32)
	global.get __stack_pointer
	end_function

# ta_wasm_stack_top(): the C stack's top, where it is when the engine first calls in.
	.globl ta_wasm_stack_top
	.type ta_wasm_stack_top,@function
ta_wasm_stack_top:
	.functype ta_wasm_stack_top () -> (i32)
	i32.const __stack_high
	end_function
