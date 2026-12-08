// Marks the pixels a character's draw shows, drawn again after it with its own vertex shader. The blend factor
// brings the character's number in the cast: fluid that meets the surface there lands on that character. It
// reads nothing the vertex shader passes, so it links with any of them.

float4 main() : SV_Target
{
	return 1.0;
}
