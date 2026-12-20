    for (;;) {
        printf("servos=%d\n", servo_count);
        motion((angles){ 180, 90 }, 40000);
        motion((angles){ -1, 45 },  40000);
        motion((angles){ 10, 90 },  20000);
        motion((angles){ 90, -1 },  20000);
    }
	