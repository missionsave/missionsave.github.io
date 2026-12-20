const osgdr cfg[] = {
	{ .angle = 0.0f, .anglemin = -180.0f, .anglemax = 180.0f,
	  .rotatedir = -1,
	  .rest_axisbegin = { 800, 1600, -250 },
	  .rest_axis      = { 0, 0, 1 },
	  .parts          = { "base2", "base_anexed_part" } 
	 },
	{ .angle = 0.0f, .anglemin = -90.0f, .anglemax = 90.0f,
	  .rotatedir = 1,
	  .rest_axisbegin = { 840, 1200, -460 },
	  .rest_axis      = { 1, 0, 0 },
	  .parts          = { "ptest" } 
	 }
};