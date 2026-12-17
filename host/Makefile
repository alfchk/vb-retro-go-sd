# vb_host: the Virtual Boy machine on a PC (make -C host)
S = ../src
M = $(S)/mednafen
SRC = vb_host.cpp $(S)/vb_machine.cpp $(M)/hw_cpu/v810/v810_cpu.cpp $(M)/hw_cpu/v810/v810_rec.cpp $(M)/vb/vip.c $(M)/vb/vsu.c \
      $(M)/vb/timer.c $(M)/vb/input.c $(M)/sound/Blip_Buffer.c $(M)/state.c $(M)/hw_cpu/v810/fpu-new/softfloat.c
DEFS = -DVB_GW -DWANT_32BPP -DMEDNAFEN_VERSION_NUMERIC=931 -DINLINE=inline -DSTDC_HEADERS -D__STDC_LIMIT_MACROS
INC = -I$(S) -I$(M) -I$(M)/include -I$(S)/compat
CFLAGS ?= -O2 -g -w
OBJ = $(patsubst %.cpp,obj/%.o,$(patsubst %.c,obj/%.o,$(notdir $(SRC))))
vpath %.c $(sort $(dir $(SRC)))
vpath %.cpp $(sort $(dir $(SRC)))
vb_host: $(OBJ)
	g++ $(OBJ) -lm -o $@
obj/%.o: %.c
	@mkdir -p obj
	gcc -c $(CFLAGS) $(DEFS) $(INC) $< -o $@
obj/%.o: %.cpp
	@mkdir -p obj
	g++ -c $(CFLAGS) $(DEFS) $(INC) $< -o $@
clean:
	rm -rf obj vb_host
