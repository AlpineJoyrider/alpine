// Would fail to link, since nothing defines does_not_exist: must never be pulled in.
void does_not_exist(void);
int unused(void) { does_not_exist(); return 0; }
